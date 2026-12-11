#include "headers.hpp"
#include <curl/curl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <vector>

#include "util/download_manager.hpp"
#include "util/stream_resolver.hpp"

namespace {
constexpr const char *USER_AGENT = "Mozilla/5.0 (Linux; Android 11; Pixel 3a) AppleWebKit/537.36 (KHTML, "
                                   "like Gecko) Chrome/83.0.4103.101 Mobile Safari/537.36";
constexpr const char *NO_SPACE_ERROR = "Not enough space on the SD card";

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

std::string part_name_for(const std::string &id) { return ".part - " + id + ".mp4"; }

std::string part_path_for(const std::string &id) { return download_dir() + part_name_for(id); }

u64 file_size(const std::string &path) {
	struct stat st;
	if (stat(path.c_str(), &st) != 0) {
		return 0;
	}
	return (u64)st.st_size;
}

// Free bytes on the SD card, or (u64)-1 when neither source answers. The FS
// service answers with the real numbers on the console. statvfs is only a
// fallback: on this platform it may have no data behind it.
u64 get_free_space(void) {
	FS_ArchiveResource resource;
	if (R_SUCCEEDED(FSUSER_GetSdmcArchiveResource(&resource)) && resource.clusterSize > 0) {
		return (u64)resource.freeClusters * (u64)resource.clusterSize;
	}
	struct statvfs st;
	if (statvfs("sdmc:/", &st) == 0 && st.f_frsize > 0) {
		return (u64)st.f_bavail * (u64)st.f_frsize;
	}
	logger.error("download", "could not read the free space of the SD card");
	return (u64)-1;
}

// One part file at a time. A part is only useful for the video that asked for
// it now, and the SD card must not fill up with forgotten pieces.
void remove_other_parts(const std::string &keep_name) {
	DIR *dir = opendir(download_dir().c_str());
	if (!dir) {
		return;
	}
	struct dirent *entry;
	while ((entry = readdir(dir))) {
		std::string name = entry->d_name;
		if (name.rfind(".part", 0) != 0 || name == keep_name) {
			continue;
		}
		remove((download_dir() + name).c_str());
	}
	closedir(dir);
}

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

struct AttemptContext {
	FILE *fp = NULL;
	const char *path = NULL;
	u64 resume_from = 0;
	u64 body_bytes = 0;
	long status = 0;
	bool open_failed = false;
	bool write_error = false;
};

size_t header_callback(char *buffer, size_t size, size_t nitems, void *userdata) {
	AttemptContext *ctx = (AttemptContext *)userdata;
	std::string line(buffer, size * nitems);

	if (line.compare(0, 5, "HTTP/") == 0) {
		// "HTTP/1.1 206" and "HTTP/2 200" both have a space before the code.
		const char *space = strchr(line.c_str(), ' ');
		if (space) {
			long code = strtol(space + 1, NULL, 10);
			if (code > 0) {
				ctx->status = code;
			}
		}
	}
	return line.size();
}

size_t write_callback(char *ptr, size_t size, size_t nmemb, void *userdata) {
	AttemptContext *ctx = (AttemptContext *)userdata;
	size_t bytes = size * nmemb;

	// A 403 page is not video data. Do not mix it into the part file.
	if (ctx->status != 200 && ctx->status != 206) {
		return bytes;
	}
	if (!ctx->fp) {
		// 206 continues the part file. 200 means the server sent the whole
		// file, so start the part again.
		ctx->fp = fopen(ctx->path, ctx->status == 206 ? "ab" : "wb");
		if (!ctx->fp) {
			ctx->open_failed = true;
			return 0;
		}
	}
	size_t written = fwrite(ptr, 1, bytes, ctx->fp);
	if (written > 0) {
		ctx->body_bytes += written;
		done_bytes += written;
	}
	return written;
}

int progress_callback(void *userdata, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
	AttemptContext *ctx = (AttemptContext *)userdata;
	u64 base = ctx->resume_from;
	if (dlnow >= 0) {
		done_bytes = base + (u64)dlnow;
	}
	if (dltotal > 0) {
		total_bytes = base + (u64)dltotal;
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
	bool restart_needed = false;
	long status_code = 0;
	std::string error;
};

DownloadAttempt download_once(const std::string &url, const std::string &tmp_path, u64 resume_from) {
	DownloadAttempt attempt;

	done_bytes = resume_from;
	total_bytes = 0;
	speed_bytes_per_sec = 0;
	speed_last_time = 0;
	speed_last_bytes = resume_from;

	AttemptContext ctx;
	ctx.path = tmp_path.c_str();
	ctx.resume_from = resume_from;

	CURL *curl = curl_easy_init();
	if (!curl) {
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
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
	curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
	curl_easy_setopt(curl, CURLOPT_HEADERDATA, &ctx);
	curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_callback);
	curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
	curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
	curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 45L);
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error_buffer);
	if (resume_from > 0) {
		curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)resume_from);
	}

	CURLcode curl_result = curl_easy_perform(curl);
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &attempt.status_code);
	curl_easy_cleanup(curl);

	if (ctx.fp) {
		if (fflush(ctx.fp) != 0 || ferror(ctx.fp)) {
			ctx.write_error = true;
		}
		if (fclose(ctx.fp) != 0) {
			ctx.write_error = true;
		}
	}

	attempt.canceled = cancel_request || thread_exit;
	if (attempt.canceled) {
		return attempt;
	}
	if (ctx.open_failed) {
		attempt.error = "Cannot open a file on the SD card";
		return attempt;
	}
	if (attempt.status_code != 200 && attempt.status_code != 206) {
		if (attempt.status_code == 416 && resume_from > 0) {
			// The part file is already at the end. Start the file again.
			attempt.restart_needed = true;
			return attempt;
		}
		attempt.error = "The server returned HTTP " + std::to_string(attempt.status_code);
		return attempt;
	}
	if (curl_result == CURLE_RANGE_ERROR) {
		// The server did not send the range we asked for.
		attempt.restart_needed = true;
		return attempt;
	}
	if (curl_result != CURLE_OK) {
		attempt.error = error_buffer[0] ? error_buffer : curl_easy_strerror(curl_result);
		return attempt;
	}
	if (ctx.write_error) {
		attempt.error = "Could not write the file on the SD card";
		return attempt;
	}
	if (ctx.body_bytes == 0) {
		attempt.error = resume_from > 0 ? "The server sent no data to continue the download"
		                               : "The downloaded file is empty";
		return attempt;
	}

	attempt.success = true;
	return attempt;
}

DownloadAttempt download_from_url(const std::string &url, const std::string &tmp_path) {
	// Continue the part file if one is there. It is the only truth about
	// how much data we already have.
	DownloadAttempt attempt = download_once(url, tmp_path, file_size(tmp_path));
	if (attempt.restart_needed) {
		remove(tmp_path.c_str());
		attempt = download_once(url, tmp_path, 0);
	}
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
	std::string tmp_path = part_path_for(id);

	state_lock.lock();
	current_tmp_path = tmp_path;
	current_job = job;
	state_lock.unlock();

	remove_other_parts(part_name_for(id));

	auto stop_for_cancel = [&]() {
		if (!thread_exit) {
			remove(tmp_path.c_str());
		}
		set_error("", "");
	};

	DownloadAttempt attempt;
	bool have_attempt = false;
	if (!job.url.empty()) {
		attempt = download_from_url(job.url, tmp_path);
		have_attempt = true;
		if (attempt.canceled) {
			stop_for_cancel();
			return;
		}
	}

	if (!have_attempt || !attempt.success) {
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
			stop_for_cancel();
			return;
		}
		if (!attempt.success) {
			set_error(id, attempt.error);
			return;
		}
	}

	{
		u64 size = file_size(tmp_path);
		if (size == 0) {
			size = done_bytes;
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
	// Part files stay on the card, so the next try continues the download.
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
	// Keep the part file. The next start continues the download from it.
	current_tmp_path.clear();
	state_lock.unlock();
}

bool DownloadManager_start(const std::string &url, const std::string &title, const std::string &video_id,
                           u64 expected_size) {
	if (url.empty() && video_id.empty()) {
		return false;
	}

	// Refuse before any data moves when the card cannot hold the rest.
	// A kept part file already holds part of the space.
	u64 needed = 0;
	if (expected_size > 0) {
		u64 part = file_size(part_path_for(make_safe_id(video_id)));
		needed = expected_size > part ? expected_size - part : 0;
	}
	u64 free_space = get_free_space();
	if (needed > free_space) {
		set_error(make_safe_id(video_id), NO_SPACE_ERROR);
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

bool DownloadManager_last_error_is_no_space(const std::string &video_id) {
	return DownloadManager_get_last_error_for(video_id) == NO_SPACE_ERROR;
}

u64 DownloadManager_get_free_space(void) {
	u64 free_space = get_free_space();
	return free_space == (u64)-1 ? 0 : free_space;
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
	remove(part_path_for(make_safe_id(video_id)).c_str());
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
