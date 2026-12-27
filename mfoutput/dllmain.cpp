/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Plugin entry points bridging AviUtl2 and the mfoutput module.
 */

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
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
LOG_HANDLE* aviutl_logger;
/**
 * \brief Shared configuration owned here; the plugin callbacks carry
 * no user data, so the state lives in static storage at the entry
 * point. The optional stays empty until a project load fills it.
 */
std::optional<mfoutput::configure::output_configuration> config{};

/**
 * \brief Returns the shared configuration, creating the default
 * one when no project load has filled it yet.
 */
mfoutput::configure::output_configuration& ensure_config() noexcept {
	if (not config.has_value()) config.emplace();
	return *config;
}

/**
 * \brief OUTPUT_PLUGIN_TABLE output callback; rejects null state and
 * forwards to mfoutput::output_file.
 */
[[gsl::suppress("f.23", justification: "Required by OUTPUT_INFO")]]
[[gsl::suppress("con.3", justification: "Required by OUTPUT_INFO")]]
bool output(OUTPUT_INFO* output_info) noexcept {
	if (output_info == nullptr or not config.has_value() or aviutl_logger == nullptr) return false;
	return mfoutput::output_file(*output_info, *config, *aviutl_logger);
}

/**
 * \brief OUTPUT_PLUGIN_TABLE configuration callback; shows the dialog.
 */
bool open_configuration_dialog(HWND window, HINSTANCE instance) {
	if (window == nullptr or instance == nullptr) return false;
	mfoutput::configure::open_dialog(ensure_config(), gsl::strict_not_null{ window }, gsl::strict_not_null{ instance });
	return true;
}

/**
 * \brief OUTPUT_PLUGIN_TABLE callback loading the project settings.
 */
[[gsl::suppress("f.23", justification: "Required by OUTPUT_INFO")]]
[[gsl::suppress("con.3", justification: "Required by OUTPUT_INFO")]]
bool load_project_configuration(PROJECT_FILE* project_file) noexcept {
	if (project_file == nullptr) return false;
	mfoutput::configure::load(config.emplace(), *project_file);
	return true;
}

/**
 * \brief OUTPUT_PLUGIN_TABLE callback storing the project settings.
 */
[[gsl::suppress("f.23", justification: "Required by OUTPUT_INFO")]]
[[gsl::suppress("con.3", justification: "Required by OUTPUT_INFO")]]
bool store_project_configuration(PROJECT_FILE* project_file) noexcept {
	if (project_file == nullptr) return false;
	return mfoutput::configure::store(ensure_config(), *project_file);
}

}

/**
 * \brief DLL entry point; forwards to WIL and selects UTF-8 locale.
 */
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
	wil::DLLMain(instance, reason, reserved);
	if (reason == DLL_PROCESS_ATTACH) std::setlocale(0, ".UTF8");
	return TRUE;
}

extern "C" {
	/**
	 * \brief Host entry point receiving the logger handle.
	 */
	__declspec(dllexport) constexpr void InitializeLogger(LOG_HANDLE* logger) noexcept {
		aviutl_logger = logger;
	}

	/**
	 * \brief Host entry point returning the static output plugin table:
	 * MP4/M4A and WMV/WMA output with project configuration.
	 */
	__declspec(dllexport) constexpr const OUTPUT_PLUGIN_TABLE* GetOutputPluginTable() noexcept {
		static constexpr OUTPUT_PLUGIN_TABLE output_plugin_table{
			OUTPUT_PLUGIN_TABLE::FLAG_VIDEO bitor OUTPUT_PLUGIN_TABLE::FLAG_AUDIO bitor OUTPUT_PLUGIN_TABLE::FLAG_PROJECT_CONFIG, //	フラグ
			L"Media Foundation 出力",					// プラグインの名前
			L"MP4 (*.mp4; *.m4a)\0"							"*.mp4;*.m4a\0"
			"Advanced Systems Format (*.wmv; *.wma)\0"		"*.wmv;*.wma\0"
			,
			L"MFOutput.auo2 (github.com/MonogoiNoobs)",	// プラグインの情報
			output,									// 出力時に呼ばれる関数へのポインタ
			open_configuration_dialog,									// 出力設定のダイアログを要求された時に呼ばれる関数へのポインタ (nullptrなら呼ばれません)
			nullptr,							// 出力設定のテキスト情報を取得する時に呼ばれる関数へのポインタ (nullptrなら呼ばれません)
			load_project_configuration,
			store_project_configuration,
		};
		return &output_plugin_table;
	}
}
