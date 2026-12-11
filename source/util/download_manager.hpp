#pragma once
#include <string>
#include <3ds.h>

/*
 * Saves a video stream (one MP4 file with picture and sound) to
 * sdmc:/3ds/FourthTube/downloads/.
 *
 * One download runs at a time. The worker thread writes the data straight to
 * the SD card, so a long video does not use the RAM. When a download stops
 * early, the part file stays, and the next try continues from it.
 */

bool DownloadManager_init(void);
void DownloadManager_exit(void);

// Starts a download. Returns false when another download is running, the
// URL is empty, or the SD card has no room for the missing bytes.
// expected_size is the full file size, or 0 when it is not known.
bool DownloadManager_start(const std::string &url, const std::string &title, const std::string &video_id,
                           u64 expected_size);

// True when the last error for this video is the no-space refusal.
bool DownloadManager_last_error_is_no_space(const std::string &video_id);

// Free bytes on the SD card, or 0 when the value is not known.
u64 DownloadManager_get_free_space(void);

void DownloadManager_cancel(void);
bool DownloadManager_is_running(void);

std::string DownloadManager_get_job_id(void);
std::string DownloadManager_get_progress_text(void);
std::string DownloadManager_get_last_error(void);
std::string DownloadManager_get_last_error_for(const std::string &video_id);

// The path of the saved file for this video id, or "" when there is no file.
// The answer is cached until the next download or delete.
std::string DownloadManager_find_file(const std::string &video_id);
bool DownloadManager_delete_file(const std::string &video_id);
void DownloadManager_invalidate_cache(void);

std::string DownloadManager_download_dir(void);
