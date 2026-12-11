#pragma once
#include <string>

/*
 * Finds a 360p MP4 stream (picture and sound in one file) for a video id.
 *
 * The YouTube player URLs that the app gets from InnerTube can return HTTP
 * 403. These helpers ask a public API for another URL.
 *
 * The player reads a file in parts, so the URL must support range requests.
 * Piped proxy URLs and Invidious googlevideo URLs both do this.
 */
std::string StreamResolver_get_playback_url(const std::string &video_id, std::string &error);
std::string StreamResolver_get_download_url(const std::string &video_id, std::string &error);
