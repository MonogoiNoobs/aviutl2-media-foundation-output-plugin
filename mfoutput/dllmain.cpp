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

#include <wil/resource.h>
#include <wil/result_macros.h>

#include <winrt/base.h>

#include <gsl/pointers>

import std;
import mfoutput;

namespace {

/**
 * \brief Host logger, set by InitializeLogger before any output.
 */
LOG_HANDLE *aviutl_logger{nullptr};
/**
 * \brief Shared configuration owned here; the plugin callbacks carry
 * no user data, so the state lives in static storage at the entry
 * point. The optional stays empty until the first snapshot or
 * project load fills it.
 * Every access is under config_srwlock, and callers work on a copy,
 * so the host may call the callbacks concurrently. The lock is
 * always taken exclusively; an SRWLOCK is used instead of
 * std::mutex so that locking cannot throw, which keeps
 * snapshot_config noexcept.
 */
std::optional<mfoutput::configure::output_configuration> config{};
wil::srwlock config_srwlock;

// snapshot_config is noexcept, so creating and copying the
// configuration must not throw either.
static_assert(std::is_nothrow_default_constructible_v<mfoutput::configure::output_configuration>);
static_assert(std::is_nothrow_copy_constructible_v<mfoutput::configure::output_configuration>);

/**
 * \brief A copy of the shared configuration, creating the default
 * one when no project load has filled it yet.
 */
mfoutput::configure::output_configuration snapshot_config() noexcept {
	auto lock{config_srwlock.lock_exclusive()};
	if (not config.has_value())
		config.emplace();
	return *config;
}

/**
 * \brief Logs the exception being handled at a plugin entry point,
 * naming the \p operation that failed. Call only from a catch
 * block. WIL failures keep their error code and throw location,
 * standard exceptions keep their message, and anything else is
 * reported without a code rather than converted. Logging itself
 * never throws out of here, and a missing logger stays silent.
 */
void log_caught_exception(std::wstring_view operation) noexcept {
	LOG_HANDLE *const logger{aviutl_logger};
	if (logger == nullptr)
		return;
	try {
		throw;
	} catch (const wil::ResultException &failed) {
		try {
			std::array<WCHAR, sizeof(WCHAR) * 1024> message{};
			wil::GetFailureLogString(message.data(), message.size(), failed.GetFailureInfo());
			logger->error(logger, std::format(L"{} failed. {}", operation, message.data()).data());
		} catch (...) {
		}
	} catch (const std::exception &failed) {
		try {
			logger->error(logger, std::format(L"{} failed. {}", operation, winrt::to_hstring(failed.what())).data());
		} catch (...) {
		}
	} catch (...) {
		try {
			logger->error(logger, std::format(L"{} failed with an unexpected error.", operation).data());
		} catch (...) {
		}
	}
}

/**
 * \brief OUTPUT_PLUGIN_TABLE output callback; rejects null state and
 * forwards to mfoutput::output_file.
 */
[[gsl::suppress("con.3", justification : "Required by OUTPUT_INFO")]] bool output(OUTPUT_INFO *output_info) noexcept {
	if (output_info == nullptr or aviutl_logger == nullptr)
		return false;
	return mfoutput::output_file(*output_info, snapshot_config(), *aviutl_logger);
}

/**
 * \brief OUTPUT_PLUGIN_TABLE configuration callback; shows the dialog.
 */
bool open_configuration_dialog(HWND window, HINSTANCE instance) noexcept {
	if (window == nullptr or instance == nullptr)
		return false;
	try {
		mfoutput::configure::output_configuration edited{snapshot_config()};
		if (mfoutput::configure::open_dialog(edited, gsl::strict_not_null{window}, gsl::strict_not_null{instance})) {
			auto lock{config_srwlock.lock_exclusive()};
			config = edited;
		}
		return true;
	} catch (...) {
		log_caught_exception(L"Configuration dialog");
		return false;
	}
}

/**
 * \brief OUTPUT_PLUGIN_TABLE callback loading the project settings.
 */
[[gsl::suppress("con.3", justification : "Required by OUTPUT_INFO")]] bool
load_project_configuration(PROJECT_FILE *project_file) noexcept {
	if (project_file == nullptr)
		return false;
	try {
		mfoutput::configure::output_configuration loaded{};
		mfoutput::configure::load(loaded, *project_file);
		auto lock{config_srwlock.lock_exclusive()};
		config = loaded;
		return true;
	} catch (...) {
		log_caught_exception(L"Loading project configuration");
		return false;
	}
}

/**
 * \brief OUTPUT_PLUGIN_TABLE callback storing the project settings.
 */
[[gsl::suppress("con.3", justification : "Required by OUTPUT_INFO")]] bool
store_project_configuration(PROJECT_FILE *project_file) noexcept {
	if (project_file == nullptr)
		return false;
	try {
		mfoutput::configure::store(snapshot_config(), *project_file);
		return true;
	} catch (...) {
		log_caught_exception(L"Storing project configuration");
		return false;
	}
}

} // namespace

/**
 * \brief DLL entry point; forwards to WIL.
 */
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
	wil::DLLMain(instance, reason, reserved);
	return TRUE;
}

extern "C" {
/**
 * \brief Host entry point receiving the logger handle.
 */
__declspec(dllexport) void InitializeLogger(LOG_HANDLE *logger) noexcept { aviutl_logger = logger; }

/**
 * \brief Host entry point returning the static output plugin table:
 * MP4/M4A and WMV/WMA output with project configuration.
 */
__declspec(dllexport) const OUTPUT_PLUGIN_TABLE *GetOutputPluginTable() noexcept {
	static constexpr OUTPUT_PLUGIN_TABLE output_plugin_table{
		.flag = WI_StaticAssertSingleBitSet(OUTPUT_PLUGIN_TABLE::FLAG_VIDEO) bitor
				WI_StaticAssertSingleBitSet(OUTPUT_PLUGIN_TABLE::FLAG_AUDIO) bitor
				WI_StaticAssertSingleBitSet(OUTPUT_PLUGIN_TABLE::FLAG_PROJECT_CONFIG),
		.name = L"Media Foundation 出力",
		.filefilter = L"MP4 (*.mp4; *.m4a)\0"
					  "*.mp4;*.m4a\0"
					  "Advanced Systems Format (*.wmv; *.wma)\0"
					  "*.wmv;*.wma\0",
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
