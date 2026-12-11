#include "headers.hpp"
#include <vector>
#include <string>
#include <algorithm>
#include <sys/stat.h>
#include <dirent.h>
#include <cstdio>

#include "scenes/downloads.hpp"
#include "scenes/video_player.hpp"
#include "ui/ui.hpp"
#include "ui/overlay.hpp"
#include "ui/views/overlay_dialog.hpp"
#include "util/download_manager.hpp"

namespace Downloads {
bool thread_suspend = false;
bool already_init = false;
bool exiting = false;

OverlayDialogView *confirm_dialog = NULL;
ScrollView *main_view = NULL;
std::string pending_delete_path;
std::string pending_delete_name;
}; // namespace Downloads
using namespace Downloads;

struct DownloadEntry {
	std::string path;
	std::string name;
	u64 size;
	time_t mtime;
};

static std::string display_title(const std::string &file_name) {
	std::string title = file_name;
	if (title.size() > 4 && title.substr(title.size() - 4) == ".mp4") {
		title.resize(title.size() - 4);
	}
	size_t bracket = title.rfind(" [");
	if (bracket != std::string::npos && title.size() && title.back() == ']') {
		title.resize(bracket);
	}
	return title;
}

static std::string format_size(u64 size) {
	char buf[64];
	if (size >= 1000000000ULL) {
		snprintf(buf, sizeof(buf), "%.2f GB", size / 1000000000.0);
	} else {
		snprintf(buf, sizeof(buf), "%.1f MB", size / 1000000.0);
	}
	return buf;
}

static std::string video_id_from_name(const std::string &name) {
	size_t open = name.rfind(" [");
	if (open == std::string::npos || name.size() < 5 || name.substr(name.size() - 4) != ".mp4") {
		return "";
	}
	size_t close = name.size() - 5; // the ']' before ".mp4"
	if (close <= open + 2 || name[close] != ']') {
		return "";
	}
	return name.substr(open + 2, close - open - 2);
}

static std::vector<DownloadEntry> scan_downloads(void) {
	std::vector<DownloadEntry> entries;
	std::string dir_path = DownloadManager_download_dir();
	DIR *dir = opendir(dir_path.c_str());
	if (dir) {
		struct dirent *entry;
		while ((entry = readdir(dir))) {
			std::string name = entry->d_name;
			if (name.size() < 5 || name.substr(name.size() - 4) != ".mp4") {
				continue;
			}
			if (name.rfind(".part", 0) == 0) {
				continue;
			}
			std::string path = dir_path + name;
			struct stat st;
			if (stat(path.c_str(), &st) != 0) {
				continue;
			}
			entries.push_back({path, name, (u64)st.st_size, st.st_mtime});
		}
		closedir(dir);
	}
	std::sort(entries.begin(), entries.end(),
	          [](const DownloadEntry &a, const DownloadEntry &b) { return a.mtime > b.mtime; });
	return entries;
}

static void rebuild(void) {
	if (main_view) {
		main_view->recursive_delete_subviews();
	}
	delete main_view;

	auto entries = scan_downloads();
	std::vector<View *> views;
	views.push_back((new TextView(0, 0, 320, MIDDLE_FONT_INTERVAL))
	                    ->set_text((std::function<std::string()>)[]() { return std::string("Downloads"); })
	                    ->set_font_size(MIDDLE_FONT_SIZE, MIDDLE_FONT_INTERVAL));
	views.push_back((new TextView(0, 0, 320, DEFAULT_FONT_INTERVAL * 3))
	                    ->set_text_lines(std::vector<std::string>{
	                        std::string("Saved on the SD card in /3ds/FourthTube/downloads."),
	                        std::string("Tap a file to play it. Downloads use about 360p.")})
	                    ->set_font_size(0.45, DEFAULT_FONT_INTERVAL)
	                    ->set_get_text_color([]() { return LIGHT0_TEXT_COLOR; }));
	u64 free_space = DownloadManager_get_free_space();
	std::string free_text = free_space == 0 ? std::string("SD free: unknown") : "SD free: " + format_size(free_space);
	views.push_back((new TextView(0, 0, 320, DEFAULT_FONT_INTERVAL))
	                    ->set_text((std::function<std::string()>) [free_text]() { return free_text; })
	                    ->set_font_size(0.45, DEFAULT_FONT_INTERVAL)
	                    ->set_get_text_color([]() { return LIGHT0_TEXT_COLOR; }));
	views.push_back((new RuleView(0, 0, 320, 2)));

	if (entries.empty()) {
		views.push_back((new TextView(0, 0, 320, DEFAULT_FONT_INTERVAL * 5))
		                    ->set_text_lines(std::vector<std::string>{
		                        std::string("No downloads yet."),
		                        std::string("Open a video and tap DOWNLOAD VIDEO"),
		                        std::string("in the PLAYBACK tab.")})
		                    ->set_font_size(0.5, DEFAULT_FONT_INTERVAL)
		                    ->set_x_alignment(TextView::XAlign::CENTER)
		                    ->set_get_text_color([]() { return LIGHT0_TEXT_COLOR; }));
	} else {
		for (auto &entry : entries) {
			std::string title = display_title(entry.name);
			auto title_lines = truncate_str(title, 230, 2, 0.5, 0.5);
			TextView *file_view = (new TextView(0, 0, 240, DEFAULT_FONT_INTERVAL * 2))
			                          ->set_text_lines(title_lines)
			                          ->set_font_size(0.5, DEFAULT_FONT_INTERVAL);
			file_view->set_get_background_color([](const View &view) {
				int darkness = std::min<int>(0xFF, 0xD0 + 0x30 * (1 - view.touch_darkness));
				if (var_night_mode) {
					darkness = 0xFF - darkness;
				}
				return COLOR_GRAY(darkness);
			});
			std::string path = entry.path;
			file_view->set_on_view_released([path](View &) {
				global_intent = Intent{SceneType::VIDEO_PLAYER, "local:" + path};
			});

			TextView *delete_view =
			    (new TextView(0, 0, 80, DEFAULT_FONT_INTERVAL * 2))
			        ->set_text((std::function<std::string()>)[]() { return std::string("DELETE"); })
			        ->set_x_alignment(TextView::XAlign::CENTER);
			delete_view->set_get_background_color([](const View &view) {
				int red = std::min<int>(0xFF, 0xD0 + 0x30 * view.touch_darkness);
				int other = 0x30 * (1 - view.touch_darkness);
				return 0xFF000000 | other << 8 | other << 16 | red;
			});
			std::string name = title;
			std::string delete_path = entry.path;
			std::string delete_id = video_id_from_name(entry.name);
			delete_view->set_on_view_released([name, delete_path, delete_id](View &) {
				pending_delete_path = delete_path;
				pending_delete_name = name;
				confirm_dialog->get_message_view()->set_text_lines(
				    std::vector<std::string>{std::string("Delete this file?"), name});
				confirm_dialog->get_message_view()->update_y_range(0, 45);
				confirm_dialog->set_buttons<std::function<std::string()>>(
				    {[]() { return std::string("CANCEL"); }, []() { return std::string("DELETE"); }},
				    [delete_id](OverlayDialogView &, int button_pressed) {
					    if (button_pressed == 1 && !pending_delete_path.empty()) {
						    if (!delete_id.empty()) {
							    DownloadManager_delete_file(delete_id);
						    } else {
							    remove(pending_delete_path.c_str());
							    DownloadManager_invalidate_cache();
						    }
						    pending_delete_path.clear();
						    var_need_refresh = true;
						    rebuild();
					    }
					    return true;
				    });
				confirm_dialog->set_is_visible(true);
				var_need_refresh = true;
			});

			HorizontalListView *row = (new HorizontalListView(0, 0, DEFAULT_FONT_INTERVAL * 2))
			                              ->set_views({file_view, delete_view});
			views.push_back(row);
			views.push_back((new RuleView(0, 0, 320, 1))->set_get_color([]() { return LIGHT2_BACK_COLOR; }));
		}
	}

	main_view = (new ScrollView(0, 0, 320, 240))->set_views(views);
}

void Downloads_init(void) {
	logger.info("downloads/init", "Initializing...");
	confirm_dialog = new OverlayDialogView(0, 0, 320, 240);
	confirm_dialog->set_is_visible(false);
	rebuild();
	already_init = true;
	thread_suspend = false;
}

void Downloads_exit(void) {
	already_init = false;
	thread_suspend = false;
	exiting = true;
	logger.info("downloads/exit", "Exited.");
}

void Downloads_suspend(void) { thread_suspend = true; }

void Downloads_resume(std::string arg) {
	(void)arg;
	rebuild();
	thread_suspend = false;
	var_need_refresh = true;
}

void Downloads_draw(void) {
	Hid_info key;
	Util_hid_query_key_state(&key);

	bool video_playing_bar_show = video_is_playing();
	int content_y_high = video_playing_bar_show ? 240 - VIDEO_PLAYING_BAR_HEIGHT : 240;
	main_view->update_y_range(0, content_y_high);

	if (var_need_refresh || !var_eco_mode) {
		var_need_refresh = false;
		Draw_frame_ready();
		video_draw_top_screen();

		Draw_screen_ready(2, DEFAULT_BACK_COLOR);

		main_view->draw();
		confirm_dialog->draw();

		if (video_playing_bar_show) {
			video_draw_playing_bar();
		}
		draw_overlay_menu(video_playing_bar_show ? 240 - OVERLAY_MENU_ICON_SIZE - VIDEO_PLAYING_BAR_HEIGHT
		                                         : 240 - OVERLAY_MENU_ICON_SIZE);

		if (Util_err_query_error_show_flag()) {
			Util_err_draw();
		}

		Draw_touch_pos();
		Draw_apply_draw();
	} else {
		gspWaitForVBlank();
	}

	if (Util_err_query_error_show_flag()) {
		Util_err_main(key);
	} else {
		update_overlay_menu(&key);

		if (confirm_dialog->is_visible) {
			confirm_dialog->update(key);
		} else {
			main_view->update(key);
		}

		if (video_playing_bar_show) {
			video_update_playing_bar(key);
		}

		if (key.p_b) {
			global_intent.next_scene = SceneType::BACK;
		}
	}
}
