/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Plugin entry points bridging AviUtl2 and the mfoutput module.
 */

#include <Windows.h>

#include <aviutl2_sdk/logger2.h>
#include <aviutl2_sdk/output2.h>

#include <wil/result_macros.h>

#include <gsl/gsl>

import std;
import mfoutput;


namespace {

/**
 * \brief Host logger, set by InitializeLogger before any output.
 */
LOG_HANDLE* aviutl_logger{ nullptr };
/**
 * \brief Shared configuration owned here; the plugin callbacks carry
 * no user data, so the state lives in static storage at the entry
 * point. The optional stays empty until a project load fills it.
 * Every access is under config_mutex, and callers work on a copy,
 * so the host may call the callbacks concurrently.
 */
std::optional<mfoutput::configure::output_configuration> config{};
std::mutex config_mutex;

/**
 * \brief A copy of the shared configuration, creating the default
 * one when no project load has filled it yet.
 */
mfoutput::configure::output_configuration snapshot_config() {
	const std::scoped_lock lock{ config_mutex };
	if (not config.has_value()) config.emplace();
	return *config;
}

/**
 * \brief OUTPUT_PLUGIN_TABLE output callback; rejects null state and
 * forwards to mfoutput::output_file.
 */
[[gsl::suppress("con.3", justification: "Required by OUTPUT_INFO")]]
bool output(OUTPUT_INFO* output_info) noexcept {
	if (output_info == nullptr or aviutl_logger == nullptr) return false;
	try {
		return mfoutput::output_file(*output_info, snapshot_config(), *aviutl_logger);
	} catch (...) {
		return false;
	}
}

/**
 * \brief OUTPUT_PLUGIN_TABLE configuration callback; shows the dialog.
 */
bool open_configuration_dialog(HWND window, HINSTANCE instance) {
	if (window == nullptr or instance == nullptr) return false;
	mfoutput::configure::output_configuration edited{ snapshot_config() };
	if (mfoutput::configure::open_dialog(edited, gsl::strict_not_null{ window }, gsl::strict_not_null{ instance })) {
		const std::scoped_lock lock{ config_mutex };
		config = edited;
	}
	return true;
}

/**
 * \brief OUTPUT_PLUGIN_TABLE callback loading the project settings.
 */
[[gsl::suppress("con.3", justification: "Required by OUTPUT_INFO")]]
bool load_project_configuration(PROJECT_FILE* project_file) noexcept {
	if (project_file == nullptr) return false;
	try {
		mfoutput::configure::output_configuration loaded{};
		mfoutput::configure::load(loaded, *project_file);
		const std::scoped_lock lock{ config_mutex };
		config = loaded;
		return true;
	} catch (...) {
		return false;
	}
}

/**
 * \brief OUTPUT_PLUGIN_TABLE callback storing the project settings.
 */
[[gsl::suppress("con.3", justification: "Required by OUTPUT_INFO")]]
bool store_project_configuration(PROJECT_FILE* project_file) noexcept {
	if (project_file == nullptr) return false;
	try {
		return mfoutput::configure::store(snapshot_config(), *project_file);
	} catch (...) {
		return false;
	}
}

}

/**
 * \brief DLL entry point; forwards to WIL and selects UTF-8 locale.
 */
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
	wil::DLLMain(instance, reason, reserved);
	if (reason == DLL_PROCESS_ATTACH) std::setlocale(0 /* LC_ALL */, ".UTF8");
	return TRUE;
}

extern "C" {
	/**
	 * \brief Host entry point receiving the logger handle.
	 */
	__declspec(dllexport) void InitializeLogger(LOG_HANDLE* logger) noexcept {
		aviutl_logger = logger;
	}

	/**
	 * \brief Host entry point returning the static output plugin table:
	 * MP4/M4A and WMV/WMA output with project configuration.
	 */
	__declspec(dllexport) const OUTPUT_PLUGIN_TABLE* GetOutputPluginTable() noexcept {
		static constexpr OUTPUT_PLUGIN_TABLE output_plugin_table{
			.flag = OUTPUT_PLUGIN_TABLE::FLAG_VIDEO bitor OUTPUT_PLUGIN_TABLE::FLAG_AUDIO bitor OUTPUT_PLUGIN_TABLE::FLAG_PROJECT_CONFIG,
			.name = L"Media Foundation 出力",
			.filefilter = L"MP4 (*.mp4; *.m4a)\0" "*.mp4;*.m4a\0"
				"Advanced Systems Format (*.wmv; *.wma)\0" "*.wmv;*.wma\0",
			.information = L"MFOutput.auo2 (github.com/MonogoiNoobs)",
			.func_output = output,
			.func_config = open_configuration_dialog,
			.func_get_config_text = nullptr,
			.func_load_project_config = load_project_configuration,
			.func_save_project_config = store_project_configuration,
		};
		return &output_plugin_table;
	}
}
