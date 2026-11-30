/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 */

#pragma warning(push)
#pragma warning(disable: 26812)
#include <CppCoreCheck/Warnings.h>
#pragma warning(pop)

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <winrt/base.h>

#include "aviutl2_sdk/logger2.h"
#include "aviutl2_sdk/output2.h"

#pragma warning(push)
#pragma warning(disable: ALL_CPPCORECHECK_WARNINGS)
#pragma warning(disable: 26433 26434 26456 28182)
#include <wil/result_macros.h>
#pragma warning(pop)

#include <gsl/pointers>

import std;
import mfop;

using namespace std;
using namespace wil;
using namespace mfop;

static LOG_HANDLE* aviutl_logger;
static configure::output_configuration* config;

auto log_error(error&& failed) {
	aviutl_logger->error(
		aviutl_logger,
		format(
			L"{} ({}, in {})",
			winrt::to_hstring(failed.error.message()).data(),
			failed.error.value(),
			winrt::to_hstring(failed.where).data()
		).data()
	);
	return failed;
}

[[gsl::suppress("f.23", justification: "Required by OUTPUT_INFO")]]
[[gsl::suppress("con.3", justification: "Required by OUTPUT_INFO")]]
constexpr auto output(OUTPUT_INFO* oip) noexcept {
	const gsl::strict_not_null oip_not_null{ oip };
	return output_file(*oip_not_null, *config, *aviutl_logger)
		.transform_error(log_error)
		.has_value();
}

constexpr auto open_configuration_dialog(HWND window, HINSTANCE instance) {
	const gsl::strict_not_null window_not_null{ window };
	const gsl::strict_not_null instance_not_null{ instance };
	configure::open_dialog(window_not_null, instance_not_null);
	return true;
}

[[gsl::suppress("f.23", justification: "Required by OUTPUT_INFO")]]
[[gsl::suppress("con.3", justification: "Required by OUTPUT_INFO")]]
constexpr auto load_project_configuration(PROJECT_FILE* project_file) {
	const gsl::strict_not_null project_file_not_null{project_file};
	config = gsl::strict_not_null{ &configure::load(*project_file_not_null) };
	return true;
}

[[gsl::suppress("f.23", justification: "Required by OUTPUT_INFO")]]
[[gsl::suppress("con.3", justification: "Required by OUTPUT_INFO")]]
constexpr auto store_project_configuration(PROJECT_FILE* project_file) {
	const gsl::strict_not_null project_file_not_null{ project_file };
	return configure::store(*project_file_not_null);
}

BOOL WINAPI DllMain([[maybe_unused]] HINSTANCE instance, DWORD reason, void* reserved) {
	wil::DLLMain(instance, reason, reserved);
	return TRUE;
}

extern "C" {
	__declspec(dllexport) constexpr auto InitializeLogger(LOG_HANDLE* logger) noexcept {
		aviutl_logger = gsl::strict_not_null{ logger };
	}

	__declspec(dllexport) constexpr auto GetOutputPluginTable() noexcept {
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
