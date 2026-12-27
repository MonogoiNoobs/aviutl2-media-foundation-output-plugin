/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Implementation of the :configure partition: settings and dialog.
 */

module;

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <windowsx.h>
#include "resource.h"

#include <gsl/gsl>

#include <aviutl2_sdk/plugin2.h>

#define HANDLE_DIALOG_MSG(hwnd, message, fn) \
	case (message): return SetDlgMsgResult((hwnd), (message), HANDLE_##message(gsl::strict_not_null{ hwnd }, (wParam), (lParam), (fn)))

module mfop;

import :configure;

import std;

using namespace std;

namespace mfop::configure {

namespace {

/**
 * \brief Project-file parameter name for the setting key \p Key.
 */
template<typename Key>
consteval gsl::czstring get_param_key() noexcept {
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
 * \brief The default settings, from the member initializers of
 * output_configuration; the load fallback and dialog reset read it.
 */
static constexpr output_configuration default_configuration{};

/**
 * \brief One persisted setting: the load and store operations for
 * its member.
 */
struct setting_descriptor {
	void (*load)(output_configuration&, const PROJECT_FILE&) noexcept;
	void (*store)(const output_configuration&, const PROJECT_FILE&) noexcept;
};

/**
 * \brief Builds the descriptor for key \p Key.
 *
 * Loading parses the stored decimal string with from_chars, requiring
 * the whole string to be consumed, and clamps the value into
 * [\p Min, \p Max]; a missing or unparsable value falls back to the
 * default. A hand-edited or corrupted project file therefore cannot
 * put the dialog or the encoder into an out-of-range state.
 */
template<typename Key, auto Member, int32_t Min, int32_t Max>
consteval setting_descriptor make_descriptor() noexcept {
	return {
		[](output_configuration& config, const PROJECT_FILE& project_file) noexcept {
			const LPCSTR raw{ project_file.get_param_string(get_param_key<Key>()) };
			const string_view v{ raw ? raw : "" };
			int32_t parsed{};
			[[gsl::suppress("bounds.1", justification: "from_chars takes a pointer range")]]
			const from_chars_result result{
				from_chars(v.data(), v.data() + v.size(), parsed)
			};
			[[gsl::suppress("bounds.1", justification: "from_chars takes a pointer range")]]
			const bool consumed_all{ result.ptr == v.data() + v.size() };
			if (not consumed_all or result.ec != errc{}) {
				config.*Member = default_configuration.*Member;
				return;
			}
			config.*Member = gsl::narrow_cast<remove_cvref_t<decltype(config.*Member)>>(
				clamp(parsed, Min, Max)
			);
		},
		[](const output_configuration& config, const PROJECT_FILE& project_file) noexcept {
			try {
				project_file.set_param_string(
					get_param_key<Key>(),
					to_string(gsl::narrow_cast<int32_t>(config.*Member)).data()
				);
			} catch (...) {
				// The host accessor reports no failure; a failed
				// conversion leaves the stored value unchanged.
			}
		}
	};
}

/**
 * \brief Every persisted setting, in load and store order.
 */
static constexpr array setting_descriptors{
	make_descriptor<video_quality, &output_configuration::video_quality, 1, 100>(),
	make_descriptor<
		audio_bit_rate, &output_configuration::audio_bit_rate,
		to_underlying(audio_bit_rates::kbps_96), to_underlying(audio_bit_rates::kbps_192)
	>(),
	make_descriptor<is_hevc_preferable, &output_configuration::is_hevc_preferable, 0, 1>(),
	make_descriptor<is_accelerated, &output_configuration::is_accelerated, 0, 1>()
};

}

/**
 * \brief Implementation of configure::load; see the :configure interface.
 */
void load(output_configuration& config, const PROJECT_FILE& project_file) noexcept {
	for (const setting_descriptor& descriptor : setting_descriptors)
		descriptor.load(config, project_file);
}

/**
 * \brief Implementation of configure::store; see the :configure interface.
 */
bool store(const output_configuration& config, const PROJECT_FILE& project_file) noexcept {
	for (const setting_descriptor& descriptor : setting_descriptors)
		descriptor.store(config, project_file);

	return true;
}

namespace {

/**
 * \brief Carries the edited configuration through DialogBoxParam
 * and DWLP_USER, which transport it as an integer. These two
 * helpers are the only places that reinterpret the pointer.
 */
intptr_t to_dialog_param(output_configuration& edited) noexcept {
	[[gsl::suppress("type.1", justification: "DialogBoxParam carries the pointer as an integer")]]
	return reinterpret_cast<intptr_t>(&edited);
}

output_configuration& edited_configuration(intptr_t param) noexcept {
	[[gsl::suppress("type.1", justification: "DialogBoxParam carries the pointer as an integer")]]
	return *reinterpret_cast<output_configuration*>(param);
}

output_configuration& edited_configuration(gsl::strict_not_null<HWND> dialog) noexcept {
	return edited_configuration(GetWindowLongPtr(dialog, DWLP_USER));
}

/**
 * \brief Fills the dialog controls from the edited copy.
 * \return False, leaving focus handling to the dialog manager.
 */
bool on_init_dialog(gsl::strict_not_null<HWND> dialog, HWND, intptr_t param) noexcept {
	SetWindowLongPtr(dialog, DWLP_USER, param);
	const output_configuration& edited{ edited_configuration(param) };
	ComboBox_AddString(GetDlgItem(dialog, IDC_COMBO2), TEXT("H.264"));
	ComboBox_AddString(GetDlgItem(dialog, IDC_COMBO2), TEXT("HEVC"));

	ComboBox_AddString(GetDlgItem(dialog, IDC_COMBO1), TEXT("96"));
	ComboBox_AddString(GetDlgItem(dialog, IDC_COMBO1), TEXT("128"));
	ComboBox_AddString(GetDlgItem(dialog, IDC_COMBO1), TEXT("160"));
	ComboBox_AddString(GetDlgItem(dialog, IDC_COMBO1), TEXT("192"));

	ComboBox_SetCurSel(GetDlgItem(dialog, IDC_COMBO2), edited.is_hevc_preferable);

	SetDlgItemInt(dialog, IDC_EDIT1, edited.video_quality, false);
	ComboBox_SetCurSel(GetDlgItem(dialog, IDC_COMBO1), edited.audio_bit_rate);

	Button_SetCheck(GetDlgItem(dialog, IDC_CHECK1), edited.is_accelerated);

	return false;
}

/**
 * \brief Handles OK, Cancel, and the reset button of the dialog.
 *
 * OK writes the controls back into the edited copy,
 * clamping the quality; reset restores the defaults in the
 * controls only.
 */
void on_command(gsl::strict_not_null<HWND> dialog, int32_t id, HWND, uint32_t) noexcept {
	output_configuration& edited{ edited_configuration(dialog) };
	switch (id) {
	case IDNO:
		if (MessageBox(dialog, TEXT("全ての設定を初期化しますか？"), TEXT("設定値のリセット"), MB_YESNO bitor MB_ICONWARNING) == IDYES) {
			ComboBox_SetCurSel(GetDlgItem(dialog, IDC_COMBO2), default_configuration.is_hevc_preferable);
			SetDlgItemInt(dialog, IDC_EDIT1, default_configuration.video_quality, false);
			ComboBox_SetCurSel(GetDlgItem(dialog, IDC_COMBO1), default_configuration.audio_bit_rate);
			Button_SetCheck(GetDlgItem(dialog, IDC_CHECK1), default_configuration.is_accelerated);
		}
		break;
	case IDOK:
		edited.is_hevc_preferable = ComboBox_GetCurSel(GetDlgItem(dialog, IDC_COMBO2)) == 1;
		edited.video_quality = clamp(GetDlgItemInt(dialog, IDC_EDIT1, nullptr, false), 1u, 100u);

		edited.audio_bit_rate = clamp(
			ComboBox_GetCurSel(GetDlgItem(dialog, IDC_COMBO1)),
			to_underlying(audio_bit_rates::kbps_96),
			to_underlying(audio_bit_rates::kbps_192)
		);
		edited.is_accelerated = Button_GetCheck(GetDlgItem(dialog, IDC_CHECK1)) == BST_CHECKED;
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
intptr_t CALLBACK config_dialog_proc(
	HWND dialog,
	uint32_t message,
	uintptr_t wParam,
	intptr_t lParam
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
void open_dialog(
	output_configuration& config,
	gsl::strict_not_null<HWND> window,
	gsl::strict_not_null<HINSTANCE> instance
) {
	output_configuration edited{ config };
	const intptr_t edited_param{ to_dialog_param(edited) };
	if (DialogBoxParam(
		instance,
		MAKEINTRESOURCE(IDD_DIALOG1),
		window,
		config_dialog_proc,
		edited_param
	) == IDOK)
		config = edited;
}
}
