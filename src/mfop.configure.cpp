/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Implementation of the :configure partition: settings and dialog.
 */

module;

#pragma warning(push)
#pragma warning(disable: 26812)
#include <CppCoreCheck/Warnings.h>
#pragma warning(pop)

#pragma warning(push)
#pragma warning(disable: ALL_CPPCORECHECK_WARNINGS)
#pragma warning(disable: 26433 26434 26456 28182)

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <tchar.h>
#include <windowsx.h>
#include "resource.h"

#include <gsl/pointers>

#include "aviutl2_sdk/plugin2.h"

#define HANDLE_DIALOG_MSG(hwnd, message, fn) \
	case (message): return SetDlgMsgResult(dialog, message, HANDLE_##message(gsl::strict_not_null{ hwnd }, (wParam), (lParam), (fn)))

/**
 * \brief Loads one setting by key, falling back to its default when
 * the stored value is missing or unparsable.
 */
#define LOAD_PARAM(config, project_file, key) do { \
	try { \
		LPCSTR v{ project_file.get_param_string(get_param_key<key>()) }; \
		config. ##key = v ? stoi(v) : get_default<key>(); \
	} catch (...) { \
		config. ##key = default_configuration. ##key; \
	} \
} while (0)

/**
 * \brief Stores one setting by key as a decimal string.
 */
#define STORE_PARAM(config, project_file, key) do {\
	project_file.set_param_string( \
		get_param_key<key>(), \
		to_string(config. ##key).data() \
	); \
} while (0)

#pragma warning(pop)

module mfop;

import :configure;

import std;

using namespace std;

namespace mfop::configure {

namespace {

/**
 * \brief Audio bit rate choices; the enumerator value is the stored
 * index and the dialog combo-box position.
 */
enum struct audio_bit_rates {
	kbps_96,
	kbps_128,
	kbps_160,
	kbps_192
};

/**
 * \brief Project-file parameter name for the setting key \p Key.
 */
template<typename Key>
consteval const char* get_param_key() noexcept {
	if (same_as<Key, video_quality>)
		return "MFOutput: Video quality";
	if (same_as<Key, audio_bit_rate>)
		return "MFOutput: Audio bit rate";
	if (same_as<Key, is_hevc_preferable>)
		return "MFOutput: Is HEVC preferable?";
	if (same_as<Key, is_accelerated>)
		return "MFOutput: Is hardware acceleration used?";

	unreachable();
}

/**
 * \brief Default stored value for the setting key \p Key.
 */
template<typename Key>
consteval int32_t get_default() noexcept {
	if (same_as<Key, video_quality>)
		return 70;
	if (same_as<Key, audio_bit_rate>)
		return to_underlying(audio_bit_rates::kbps_192);
	if (same_as<Key, is_hevc_preferable>)
		return FALSE;
	if (same_as<Key, is_accelerated>)
		return BST_UNCHECKED;


	unreachable();
}

/**
 * \brief The shared configuration edited by the dialog and persisted
 * to the project file.
 */
static constinit output_configuration g_temp{
	get_default<video_quality>(),
	get_default<audio_bit_rate>(),
	get_default<is_hevc_preferable>(),
	get_default<is_accelerated>()
};

}

/**
 * \brief Implementation of configure::load; see the :configure interface.
 */
constexpr output_configuration& load(const PROJECT_FILE& project_file) {
	LOAD_PARAM(g_temp, project_file, video_quality);
	LOAD_PARAM(g_temp, project_file, audio_bit_rate);
	LOAD_PARAM(g_temp, project_file, is_hevc_preferable);
	LOAD_PARAM(g_temp, project_file, is_accelerated);

	// A hand-edited or corrupted project file must not put the dialog or
	// the encoder into an out-of-range state.
	g_temp.video_quality = clamp(g_temp.video_quality, 1, 100);
	g_temp.audio_bit_rate = clamp(
		g_temp.audio_bit_rate,
		to_underlying(audio_bit_rates::kbps_96),
		to_underlying(audio_bit_rates::kbps_192)
	);
	g_temp.is_hevc_preferable = g_temp.is_hevc_preferable != FALSE;
	g_temp.is_accelerated = g_temp.is_accelerated != BST_UNCHECKED ? BST_CHECKED : BST_UNCHECKED;

	return g_temp;
}

/**
 * \brief Implementation of configure::store; see the :configure interface.
 */
constexpr bool store(const PROJECT_FILE& project_file) {
	STORE_PARAM(g_temp, project_file, video_quality);
	STORE_PARAM(g_temp, project_file, audio_bit_rate);
	STORE_PARAM(g_temp, project_file, is_hevc_preferable);
	STORE_PARAM(g_temp, project_file, is_accelerated);

	return true;
}

namespace {

/**
 * \brief Fills the dialog controls from the shared configuration.
 * \return False, leaving focus handling to the dialog manager.
 */
constexpr bool on_init_dialog(gsl::strict_not_null<HWND> dialog, HWND, intptr_t) noexcept {
	ComboBox_AddString(GetDlgItem(dialog, IDC_COMBO2), _T("H.264"));
	ComboBox_AddString(GetDlgItem(dialog, IDC_COMBO2), _T("HEVC"));

	ComboBox_AddString(GetDlgItem(dialog, IDC_COMBO1), _T("96"));
	ComboBox_AddString(GetDlgItem(dialog, IDC_COMBO1), _T("128"));
	ComboBox_AddString(GetDlgItem(dialog, IDC_COMBO1), _T("160"));
	ComboBox_AddString(GetDlgItem(dialog, IDC_COMBO1), _T("192"));

	ComboBox_SetCurSel(GetDlgItem(dialog, IDC_COMBO2), g_temp.is_hevc_preferable);

	SetDlgItemInt(dialog, IDC_EDIT1, g_temp.video_quality, false);
	ComboBox_SetCurSel(GetDlgItem(dialog, IDC_COMBO1), g_temp.audio_bit_rate);

	Button_SetCheck(GetDlgItem(dialog, IDC_CHECK1), g_temp.is_accelerated);

	return false;
}

/**
 * \brief Handles OK, Cancel, and the reset button of the dialog.
 *
 * OK writes the controls back into the shared configuration,
 * clamping the quality; reset restores the defaults in the
 * controls only.
 */
constexpr void on_command(gsl::strict_not_null<HWND> dialog, int32_t id, HWND, uint32_t) noexcept {
	switch (id) {
	case IDNO:
		if (MessageBox(dialog, _T("全ての設定を初期化しますか？"), _T("設定値のリセット"), MB_YESNO bitor MB_ICONWARNING) == IDYES) {
			ComboBox_SetCurSel(GetDlgItem(dialog, IDC_COMBO2), default_configuration.is_hevc_preferable);
			SetDlgItemInt(dialog, IDC_EDIT1, default_configuration.video_quality, false);
			ComboBox_SetCurSel(GetDlgItem(dialog, IDC_COMBO1), default_configuration.audio_bit_rate);
			Button_SetCheck(GetDlgItem(dialog, IDC_CHECK1), default_configuration.is_accelerated);
		}
		break;
	case IDOK:
		g_temp.is_hevc_preferable = ComboBox_GetCurSel(GetDlgItem(dialog, IDC_COMBO2));
		g_temp.video_quality = clamp(GetDlgItemInt(dialog, IDC_EDIT1, nullptr, false), 1u, 100u);

		g_temp.audio_bit_rate = ComboBox_GetCurSel(GetDlgItem(dialog, IDC_COMBO1));
		g_temp.is_accelerated = Button_GetCheck(GetDlgItem(dialog, IDC_CHECK1));
		[[fallthrough]];
	case IDCANCEL:
		EndDialog(dialog, id);
		[[fallthrough]];
	default:
		break;
	}
}

/**
 * \brief Dialog procedure dispatching WM_INITDIALOG and WM_COMMAND.
 */
constexpr intptr_t CALLBACK config_dialog_proc(
	HWND dialog,
	uint32_t message,
	uintptr_t wParam,
	[[maybe_unused]] intptr_t lParam
) noexcept {
	switch (message) {
		HANDLE_DIALOG_MSG(dialog, WM_INITDIALOG, on_init_dialog);
		HANDLE_DIALOG_MSG(dialog, WM_COMMAND, on_command);

	default:
		return false;
	}
}

}

/**
 * \brief Implementation of configure::open_dialog; see the :configure
 * interface.
 */
constexpr void open_dialog(
	gsl::strict_not_null<HWND> window,
	gsl::strict_not_null<HINSTANCE> instance
) {
	DialogBox(
		instance,
		MAKEINTRESOURCE(IDD_DIALOG1),
		window,
		config_dialog_proc
	);
}
}
