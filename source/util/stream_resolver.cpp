#include "headers.hpp"
#include <curl/curl.h>
#include <vector>

#include "rapidjson_wrapper.hpp"
#include "util/stream_resolver.hpp"

namespace {
constexpr const char *USER_AGENT = "Mozilla/5.0 (Linux; Android 11; Pixel 3a) AppleWebKit/537.36 (KHTML, like "
                                   "Gecko) Chrome/83.0.4103.101 Mobile Safari/537.36";
constexpr const char *INVIDIOUS_API = "https://yt.chocolatemoo53.com/api/v1/videos/";
// More than one instance makes this less likely to break when one is down.
constexpr const char *PIPED_APIS[] = {"https://api.piped.private.coffee/streams/",
                                      "https://pipedapi.ducks.party/streams/"};
constexpr size_t MAX_JSON_BYTES = 4 * 1024 * 1024;

size_t write_callback(char *ptr, size_t size, size_t nmemb, void *userdata) {
	std::string *out = (std::string *)userdata;
	size_t len = size * nmemb;
	if (out->size() + len > MAX_JSON_BYTES) {
		return 0;
	}
	out->append(ptr, len);
	return len;
}

bool http_get_json(const std::string &url, std::string &body, std::string &error) {
	body.clear();
	// Keep one handle alive for the app's life: every attempt to a fresh handle
	// paid a new TCP + TLS handshake. The lock is needed because both the video
	// player and the download worker can resolve streams at the same time.
	static Mutex handle_lock;
	static CURL *curl = NULL;
	handle_lock.lock();
	if (!curl) {
		curl = curl_easy_init();
	}
	if (!curl) {
		error = "curl_easy_init() failed";
		handle_lock.unlock();
		return false;
	}
	curl_easy_reset(curl);

	char error_buffer[CURL_ERROR_SIZE];
	memset(error_buffer, 0, sizeof(error_buffer));

	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_USERAGENT, USER_AGENT);
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
	curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error_buffer);
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

	CURLcode result = curl_easy_perform(curl);
	long status_code = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status_code);
	handle_lock.unlock();

	if (result != CURLE_OK) {
		error = error_buffer[0] ? error_buffer : curl_easy_strerror(result);
		return false;
	}
	if (status_code != 200) {
		error = "HTTP " + std::to_string(status_code);
		return false;
	}
	if (body.empty()) {
		error = "empty answer";
		return false;
	}
	return true;
}

std::string pick_mp4_url(RJson streams) {
	std::string fallback;
	for (auto item : streams.array_items()) {
		if (!item["url"].is_valid()) {
			continue;
		}
		std::string url = item["url"].string_value();
		if (url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0) {
			continue;
		}
		if (item["videoOnly"].bool_value()) {
			continue;
		}
		std::string mime = item["mimeType"].string_value();
		if (mime.empty()) {
			mime = item["type"].string_value();
		}
		if (mime.find("video/mp4") == std::string::npos) {
			continue;
		}
		bool is_18 = item["itag"].int_value() == 18 || item["itag"].string_value() == "18";
		if (is_18) {
			return url;
		}
		if (fallback.empty()) {
			fallback = url;
		}
	}
	return fallback;
}

bool parse_streams(const std::string &json, const char *key, std::string &url) {
	rapidjson::Document document;
	std::string parse_error;
	RJson root = RJson::parse(document, json.c_str(), parse_error);
	if (!root.is_valid()) {
		return false;
	}
	url = pick_mp4_url(root[key]);
	return !url.empty();
}

bool get_invidious_url(const std::string &video_id, std::string &url, std::string &error) {
	// This public instance sometimes answers with an empty format list. Try a few times.
	for (int attempt = 0; attempt < 2; attempt++) {
		std::string body;
		std::string http_error;
		if (http_get_json(std::string(INVIDIOUS_API) + video_id, body, http_error) &&
		    parse_streams(body, "formatStreams", url)) {
			return true;
		}
		if (error.empty()) {
			error = "Invidious: " + (http_error.empty() ? std::string("no MP4 stream") : http_error);
		}
		usleep(150000);
	}
	return false;
}

bool get_piped_url(const std::string &video_id, std::string &url, std::string &error) {
	for (auto api : PIPED_APIS) {
		std::string body;
		std::string http_error;
		if (http_get_json(std::string(api) + video_id, body, http_error) &&
		    parse_streams(body, "videoStreams", url)) {
			return true;
		}
		if (error.empty()) {
			error = "Piped: " + (http_error.empty() ? std::string("no MP4 stream") : http_error);
		}
	}
	return false;
}

bool is_valid_video_id(const std::string &video_id) {
	if (video_id.size() != 11) {
		return false;
	}
	for (char c : video_id) {
		if (!isalnum((unsigned char)c) && c != '-' && c != '_') {
			return false;
		}
	}
	return true;
}
} // namespace

static std::string find_stream_url(const std::string &video_id, std::string &error) {
	std::string url;
	std::string piped_error;
	if (get_piped_url(video_id, url, piped_error)) {
		return url;
	}
	std::string invidious_error;
	if (get_invidious_url(video_id, url, invidious_error)) {
		return url;
	}
	error = piped_error;
	if (!invidious_error.empty()) {
		if (!error.empty()) {
			error += " / ";
		}
		error += invidious_error;
	}
	if (error.empty()) {
		error = "no stream found";
	}
	return "";
}

std::string StreamResolver_get_playback_url(const std::string &video_id, std::string &error) {
	error.clear();
	if (!is_valid_video_id(video_id)) {
		error = "bad video id";
		return "";
	}
	return find_stream_url(video_id, error);
}

std::string StreamResolver_get_download_url(const std::string &video_id, std::string &error) {
	error.clear();
	if (!is_valid_video_id(video_id)) {
		error = "bad video id";
		return "";
	}
	return find_stream_url(video_id, error);
}
