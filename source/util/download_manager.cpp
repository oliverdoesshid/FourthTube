#include "headers.hpp"
#include <curl/curl.h>
#include <sys/stat.h>
#include <dirent.h>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <vector>

#include "util/download_manager.hpp"
#include "util/stream_resolver.hpp"

namespace {
constexpr const char *USER_AGENT = "Mozilla/5.0 (Linux; Android 11; Pixel 3a) AppleWebKit/537.36 (KHTML, "
                                   "like Gecko) Chrome/83.0.4103.101 Mobile Safari/537.36";

struct DownloadJob {
	std::string url;
	std::string title;
	std::string id;
};

Mutex state_lock;
Thread worker_thread;
volatile bool thread_exit = false;
volatile bool running = false;
volatile bool cancel_request = false;

DownloadJob pending_job;
bool pending_job_ready = false;
DownloadJob current_job;

volatile u64 done_bytes = 0;
volatile u64 total_bytes = 0;
volatile u64 speed_bytes_per_sec = 0;

std::string last_error;
std::string last_error_id;
std::string current_tmp_path;

std::string cached_id;
std::string cached_path;

u64 speed_last_time = 0;
u64 speed_last_bytes = 0;

std::string download_dir() { return std::string("sdmc:") + DEF_MAIN_DIR + "downloads/"; }

bool ends_with(const std::string &str, const std::string &suffix) {
	return str.size() >= suffix.size() && str.compare(str.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string make_safe_name(const std::string &input) {
	std::string out;
	for (unsigned char c : input) {
		if (c < 0x20 || c == 0x7F || strchr("/\\:*?\"<>|", c)) {
			out.push_back(' ');
		} else {
			out.push_back((char)c);
		}
	}
	while (!out.empty() && (out.back() == ' ' || out.back() == '.')) {
		out.pop_back();
	}
	// FAT32 has a 255 byte name limit. 110 leaves room for " [video_id].mp4".
	constexpr size_t MAX_NAME_BYTES = 110;
	if (out.size() > MAX_NAME_BYTES) {
		size_t cut = MAX_NAME_BYTES;
		while (cut > 0 && (out[cut] & 0xC0) == 0x80) {
			cut--;
		}
		out.resize(cut);
		while (!out.empty() && (out.back() == ' ' || out.back() == '.')) {
			out.pop_back();
		}
	}
	if (out.empty()) {
		out = "video";
	}
	return out;
}

std::string make_safe_id(const std::string &input) {
	std::string out;
	for (char c : input) {
		if (isalnum((unsigned char)c) || c == '-' || c == '_') {
			out.push_back(c);
		}
	}
	return out;
}

void set_error(const std::string &id, const std::string &message) {
	state_lock.lock();
	last_error = message;
	last_error_id = id;
	state_lock.unlock();
	var_need_refresh = true;
}

size_t write_callback(char *ptr, size_t size, size_t nmemb, void *userdata) {
	FILE *fp = (FILE *)userdata;
	size_t written = fwrite(ptr, size, nmemb, fp);
	done_bytes += written * size;
	return written * size;
}

int progress_callback(void *, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
	if (dlnow >= 0) {
		done_bytes = dltotal > 0 ? std::min<u64>(dlnow, dltotal) : (u64)dlnow;
	}
	if (dltotal > 0) {
		total_bytes = dltotal;
	}
	u64 now = osGetTime();
	if (speed_last_time == 0) {
		speed_last_time = now;
		speed_last_bytes = done_bytes;
	} else if (now >= speed_last_time + 500) {
		u64 elapsed = now - speed_last_time;
		u64 bytes = done_bytes >= speed_last_bytes ? done_bytes - speed_last_bytes : 0;
		speed_bytes_per_sec = elapsed ? bytes * 1000 / elapsed : 0;
		speed_last_time = now;
		speed_last_bytes = done_bytes;
	}
	var_need_refresh = true;

	if (cancel_request || thread_exit) {
		return 1;
	}
	return 0;
}

struct DownloadAttempt {
	bool success = false;
	bool canceled = false;
	long status_code = 0;
	std::string error;
};

DownloadAttempt download_from_url(const std::string &url, const std::string &tmp_path) {
	DownloadAttempt attempt;

	done_bytes = 0;
	total_bytes = 0;
	speed_bytes_per_sec = 0;
	speed_last_time = 0;
	speed_last_bytes = 0;

	FILE *fp = fopen(tmp_path.c_str(), "wb");
	if (!fp) {
		attempt.error = "Cannot open a file on the SD card";
		return attempt;
	}

	CURL *curl = curl_easy_init();
	if (!curl) {
		fclose(fp);
		attempt.error = "curl_easy_init() failed";
		return attempt;
	}

	char error_buffer[CURL_ERROR_SIZE];
	memset(error_buffer, 0, sizeof(error_buffer));

	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
	curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 102400L);
	curl_easy_setopt(curl, CURLOPT_USERAGENT, USER_AGENT);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, fp);
	curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_callback);
	curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 45L);
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error_buffer);

	CURLcode curl_result = curl_easy_perform(curl);
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &attempt.status_code);
	curl_easy_cleanup(curl);

	attempt.canceled = cancel_request || thread_exit;
	bool write_error = ferror(fp) != 0;
	if (fclose(fp) != 0) {
		write_error = true;
	}

	if (attempt.canceled) {
		remove(tmp_path.c_str());
		return attempt;
	}
	if (curl_result != CURLE_OK) {
		attempt.error = error_buffer[0] ? error_buffer : curl_easy_strerror(curl_result);
		remove(tmp_path.c_str());
		return attempt;
	}
	if (attempt.status_code != 200 && attempt.status_code != 206) {
		attempt.error = "The server returned HTTP " + std::to_string(attempt.status_code);
		remove(tmp_path.c_str());
		return attempt;
	}
	if (write_error) {
		attempt.error = "Could not write the file on the SD card";
		remove(tmp_path.c_str());
		return attempt;
	}
	if (done_bytes == 0) {
		struct stat st;
		if (stat(tmp_path.c_str(), &st) == 0 && st.st_size > 0) {
			done_bytes = st.st_size;
		}
	}
	if (done_bytes == 0) {
		attempt.error = "The downloaded file is empty";
		remove(tmp_path.c_str());
		return attempt;
	}

	attempt.success = true;
	return attempt;
}

void run_download(const DownloadJob &job) {
	done_bytes = 0;
	total_bytes = 0;
	speed_bytes_per_sec = 0;
	speed_last_time = 0;
	speed_last_bytes = 0;

	mkdir(download_dir().c_str(), 0777);

	std::string id = make_safe_id(job.id);
	if (id.empty()) {
		id = "video";
	}
	std::string name = make_safe_name(job.title.empty() ? "video" : job.title) + " [" + id + "].mp4";
	std::string final_path = download_dir() + name;
	std::string tmp_path = download_dir() + ".part - " + id + ".mp4";

	state_lock.lock();
	current_tmp_path = tmp_path;
	current_job = job;
	state_lock.unlock();

	remove(tmp_path.c_str());

	DownloadAttempt attempt;
	if (!job.url.empty()) {
		attempt = download_from_url(job.url, tmp_path);
		if (attempt.success) {
			goto finalize;
		}
		if (attempt.canceled) {
			set_error("", "");
			return;
		}
	}

	{
		// The direct YouTube URLs often answer with HTTP 403. Ask another API for a URL.
		std::string resolver_error;
		std::string fallback_url = StreamResolver_get_download_url(job.id, resolver_error);
		if (fallback_url.empty()) {
			std::string message = attempt.error;
			if (!resolver_error.empty()) {
				if (!message.empty()) {
					message += " / ";
				}
				message += resolver_error;
			}
			if (message.empty()) {
				message = "No stream URL found";
			}
			set_error(id, message);
			return;
		}

		attempt = download_from_url(fallback_url, tmp_path);
		if (attempt.canceled) {
			set_error("", "");
			return;
		}
		if (!attempt.success) {
			set_error(id, attempt.error);
			return;
		}
	}

finalize:
	{
		u64 size = done_bytes;
		if (size == 0) {
			struct stat st;
			if (stat(tmp_path.c_str(), &st) == 0 && st.st_size > 0) {
				size = st.st_size;
			}
		}
		if (size == 0) {
			remove(tmp_path.c_str());
			set_error(id, "The downloaded file is empty");
			return;
		}

		remove(final_path.c_str());
		if (rename(tmp_path.c_str(), final_path.c_str()) != 0) {
			remove(tmp_path.c_str());
			set_error(id, "Could not save the file on the SD card");
			return;
		}

		if (total_bytes == 0) {
			total_bytes = size;
		}
		done_bytes = size;

		state_lock.lock();
		cached_id.clear();
		cached_path.clear();
		state_lock.unlock();

		logger.info("download", "saved " + final_path);
		var_need_refresh = true;
	}
}

void worker_thread_func(void *) {
	while (!thread_exit) {
		DownloadJob job;
		bool have_job = false;

		state_lock.lock();
		if (pending_job_ready && !running) {
			job = pending_job;
			pending_job_ready = false;
			running = true;
			cancel_request = false;
			have_job = true;
		}
		state_lock.unlock();

		if (!have_job) {
			usleep(100000);
			continue;
		}

		run_download(job);

		state_lock.lock();
		running = false;
		cancel_request = false;
		state_lock.unlock();
		var_need_refresh = true;
		usleep(10000);
	}
	threadExit(0);
}
} // namespace

std::string DownloadManager_download_dir(void) { return download_dir(); }

bool DownloadManager_init(void) {
	if (worker_thread) {
		return true;
	}
	mkdir(download_dir().c_str(), 0777);
	// Remove pieces from an earlier run that stopped while it was downloading.
	DIR *dir = opendir(download_dir().c_str());
	if (dir) {
		struct dirent *entry;
		while ((entry = readdir(dir))) {
			std::string name = entry->d_name;
			if (name.rfind(".part", 0) == 0) {
				remove((download_dir() + name).c_str());
			}
		}
		closedir(dir);
	}
	curl_global_init(CURL_GLOBAL_DEFAULT);
	thread_exit = false;
	worker_thread = threadCreate(worker_thread_func, NULL, DEF_STACKSIZE, DEF_THREAD_PRIORITY_NORMAL, 0, false);
	if (!worker_thread) {
		logger.error("download", "threadCreate() failed");
		return false;
	}
	return true;
}

void DownloadManager_exit(void) {
	if (!worker_thread) {
		return;
	}
	cancel_request = true;
	thread_exit = true;
	if (!threadJoin(worker_thread, 10000000000)) {
		// Do not free or touch the temporary file while the worker may still use it.
		logger.error("download", "download thread did not stop");
		return;
	}
	threadFree(worker_thread);
	worker_thread = 0;

	state_lock.lock();
	if (!current_tmp_path.empty()) {
		remove(current_tmp_path.c_str());
	}
	current_tmp_path.clear();
	state_lock.unlock();
}

bool DownloadManager_start(const std::string &url, const std::string &title, const std::string &video_id) {
	if (url.empty() && video_id.empty()) {
		return false;
	}
	state_lock.lock();
	if (running || pending_job_ready) {
		state_lock.unlock();
		return false;
	}
	pending_job.url = url;
	pending_job.title = title;
	pending_job.id = video_id;
	pending_job_ready = true;
	last_error.clear();
	last_error_id.clear();
	done_bytes = 0;
	total_bytes = 0;
	speed_bytes_per_sec = 0;
	state_lock.unlock();
	var_need_refresh = true;
	return true;
}

void DownloadManager_cancel(void) {
	if (running) {
		cancel_request = true;
		var_need_refresh = true;
	}
}

bool DownloadManager_is_running(void) { return running; }

std::string DownloadManager_get_job_id(void) {
	state_lock.lock();
	std::string id = running ? current_job.id : pending_job.id;
	state_lock.unlock();
	return id;
}

std::string DownloadManager_get_progress_text(void) {
	u64 done = done_bytes;
	u64 total = total_bytes;
	u64 speed = speed_bytes_per_sec;
	if (total > 0) {
		int percent = (int)(done * 100 / total);
		percent = std::min(100, std::max(0, percent));
		std::string res = std::to_string(percent) + "%";
		if (speed > 0) {
			char buf[32];
			snprintf(buf, sizeof(buf), " %.1fMB/s", speed / 1000000.0);
			res += buf;
		}
		return res;
	}
	char buf[32];
	snprintf(buf, sizeof(buf), "%.1fMB", done / 1000000.0);
	return buf;
}

std::string DownloadManager_get_last_error(void) {
	state_lock.lock();
	std::string error = last_error;
	state_lock.unlock();
	return error;
}

std::string DownloadManager_get_last_error_for(const std::string &video_id) {
	state_lock.lock();
	std::string error;
	if (make_safe_id(video_id) == make_safe_id(last_error_id)) {
		error = last_error;
	}
	state_lock.unlock();
	return error;
}

std::string DownloadManager_find_file(const std::string &video_id) {
	std::string id = make_safe_id(video_id);
	if (id.empty()) {
		return "";
	}

	state_lock.lock();
	if (cached_id == id) {
		std::string res = cached_path;
		state_lock.unlock();
		return res;
	}
	state_lock.unlock();

	std::string suffix = " [" + id + "].mp4";
	std::string result;
	DIR *dir = opendir(download_dir().c_str());
	if (dir) {
		struct dirent *entry;
		while ((entry = readdir(dir))) {
			std::string name = entry->d_name;
			if (ends_with(name, suffix)) {
				result = download_dir() + name;
				break;
			}
		}
		closedir(dir);
	}

	state_lock.lock();
	cached_id = id;
	cached_path = result;
	state_lock.unlock();
	return result;
}

bool DownloadManager_delete_file(const std::string &video_id) {
	std::string path = DownloadManager_find_file(video_id);
	if (path.empty()) {
		return false;
	}
	if (running) {
		state_lock.lock();
		std::string cur_id = current_job.id;
		state_lock.unlock();
		if (make_safe_id(video_id) == make_safe_id(cur_id)) {
			return false; // the file would come back when the download ends
		}
	}
	bool ok = remove(path.c_str()) == 0;
	DownloadManager_invalidate_cache();
	var_need_refresh = true;
	return ok;
}

void DownloadManager_invalidate_cache(void) {
	state_lock.lock();
	cached_id.clear();
	cached_path.clear();
	state_lock.unlock();
}
