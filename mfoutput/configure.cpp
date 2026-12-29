/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Implementation of the :configure partition: settings and dialog.
 */

module;

#include "resource.h"
#include <Windows.h>
#include <windowsx.h>

#include <gsl/pointers>
#include <gsl/util>

#include <aviutl2_sdk/plugin2.h>

#include <wil/result_macros.h>
#include <wil/stl.h>

module mfoutput;

import :configure;

import mfoutput.media_types;

import std;

namespace mfoutput::configure {

namespace {

using nonnull_zu8string_view = wil::basic_zstring_view<char8_t, wil::nonnull_zstring_view_traits<char8_t>>;

template <typename Key> struct setting_key_traits;
template <> struct setting_key_traits<video_quality> {
	static constexpr auto member = &output_configuration::video_quality;
};
template <> struct setting_key_traits<audio_bit_rate> {
	static constexpr auto member = &output_configuration::audio_bit_rate;
};
template <> struct setting_key_traits<prefers_hevc> {
	static constexpr auto member = &output_configuration::prefers_hevc;
};
template <> struct setting_key_traits<is_accelerated> {
	static constexpr auto member = &output_configuration::is_accelerated;
};

/**
 * \brief Project-file parameter name for the setting key \p Key.
 */
template <typename Key> consteval nonnull_zu8string_view get_param_key() noexcept {
	if constexpr (std::same_as<Key, video_quality>)
		return u8"MFOutput: Video quality";
	if constexpr (std::same_as<Key, audio_bit_rate>)
		return u8"MFOutput: Audio bit rate";
	if constexpr (std::same_as<Key, prefers_hevc>)
		return u8"MFOutput: Is HEVC preferable?";
	if constexpr (std::same_as<Key, is_accelerated>)
		return u8"MFOutput: Is hardware acceleration used?";

	std::unreachable();
}

/**
 * \brief The host parameter name as LPCSTR. PROJECT_FILE expects
 * UTF-8 text through LPCSTR (the SDK sample passes u8 literals);
 * this is the only place that reinterprets the key pointer.
 */
LPCSTR to_param_key(nonnull_zu8string_view key) noexcept {
	[[gsl::suppress(
		"type.1",
		justification : "PROJECT_FILE takes UTF-8 text as LPCSTR")]] return reinterpret_cast<LPCSTR>(key.data());
}

/**
 * \brief Assigns a clamped stored value to a setting member; the
 * quality member's type clamps again on construction.
 */
template <typename Member> void assign_setting(Member &member, std::int32_t value) noexcept {
	member = gsl::narrow_cast<std::remove_cvref_t<Member>>(value);
}
void assign_setting(media_types::video_quality_value &member, std::int32_t value) noexcept {
	member = media_types::video_quality_value{value};
}

/**
 * \brief The stored decimal value of a setting member.
 */
template <typename Member> std::int32_t stored_setting(const Member &member) noexcept {
	return gsl::narrow_cast<std::int32_t>(member);
}
std::int32_t stored_setting(const media_types::video_quality_value &member) noexcept {
	return gsl::narrow_cast<std::int32_t>(member.value);
}

/**
 * \brief The default settings, from the member initializers of
 * output_configuration; the load fallback and dialog reset read it.
 */
constexpr output_configuration default_configuration{};

/**
 * \brief One persisted setting: the load and store operations for
 * its member.
 */
struct setting_descriptor {
	void (*load)(output_configuration &, const PROJECT_FILE &);
	void (*store)(const output_configuration &, PROJECT_FILE &);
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
template <typename Key, std::int32_t Min, std::int32_t Max> consteval setting_descriptor make_descriptor() noexcept {
	return {
		[](output_configuration &config, const PROJECT_FILE &project_file) {
			const LPCSTR raw{project_file.get_param_string(to_param_key(get_param_key<Key>()))};
			const std::string_view v{raw ? raw : ""};
			std::int32_t parsed{};
			[[gsl::suppress("bounds.1",
							justification : "from_chars takes a pointer range")]] const std::from_chars_result result{
				std::from_chars(v.data(), v.data() + v.size(), parsed)};
			[[gsl::suppress("bounds.1", justification : "from_chars takes a pointer range")]] const bool consumed_all{
				result.ptr == v.data() + v.size()};
			if (not consumed_all or result.ec != std::errc{}) {
				config.*setting_key_traits<Key>::member = default_configuration.*setting_key_traits<Key>::member;
				return;
			}
			assign_setting(config.*setting_key_traits<Key>::member, std::clamp(parsed, Min, Max));
		},
		[](const output_configuration &config, PROJECT_FILE &project_file) {
			project_file.set_param_string(
				to_param_key(get_param_key<Key>()),
				std::to_string(stored_setting(config.*setting_key_traits<Key>::member)).data());
		}};
}

/**
 * \brief Every persisted setting, in load and store order.
 */
constexpr std::array setting_descriptors{
	make_descriptor<video_quality, media_types::video_quality_value::minimum,
					media_types::video_quality_value::maximum>(),
	make_descriptor<audio_bit_rate, std::to_underlying(media_types::audio_bit_rate_choice::kbps_96),
					std::to_underlying(media_types::audio_bit_rate_choice::kbps_192)>(),
	make_descriptor<prefers_hevc, 0, 1>(), make_descriptor<is_accelerated, 0, 1>()};

} // namespace

/**
 * \brief Implementation of configure::load; see the :configure interface.
 */
[[gsl::suppress("f.6", justification : "Descriptor load may throw; noexcept would terminate")]] void
load(output_configuration &config, const PROJECT_FILE &project_file) {
	for (const setting_descriptor &descriptor : setting_descriptors)
		descriptor.load(config, project_file);
}

/**
 * \brief Implementation of configure::store; see the :configure interface.
 */
[[gsl::suppress("f.6", justification : "Descriptor store may throw; noexcept would terminate")]] void
store(const output_configuration &config, PROJECT_FILE &project_file) {
	for (const setting_descriptor &descriptor : setting_descriptors)
		descriptor.store(config, project_file);
}

namespace {

/**
 * \brief State carried through the modal dialog: the edited copy
 * plus a failure record, so a control failure inside the noexcept
 * procedure is distinguishable from the user pressing Cancel and
 * can be thrown by open_dialog instead of vanishing.
 */
struct dialog_state {
	output_configuration edited_configuration_copy;
	bool failed{};
	DWORD error{};
};

/**
 * \brief Carries the dialog state through DialogBoxParam and
 * DWLP_USER, which transport it as an integer. These two helpers
 * are the only places that reinterpret the pointer.
 */
LPARAM to_dialog_param(dialog_state &state) noexcept {
	[[gsl::suppress(
		"type.1",
		justification : "DialogBoxParam carries the pointer as an integer")]] return reinterpret_cast<LPARAM>(&state);
}

dialog_state &dialog_state_from_param(LPARAM param) noexcept {
	[[gsl::suppress(
		"type.1",
		justification : "DialogBoxParam carries the pointer as an integer")]] return *reinterpret_cast<dialog_state
																										   *>(param);
}

dialog_state &dialog_state_from_dialog(gsl::strict_not_null<HWND> dialog) noexcept {
	return dialog_state_from_param(GetWindowLongPtrW(dialog, DWLP_USER));
}

void fail_dialog(gsl::strict_not_null<HWND> dialog, dialog_state &state) noexcept {
	state.failed = true;
	const DWORD error{GetLastError()};
	// Some control failures do not set the last error; record a
	// definite failure code so open_dialog can throw it as-is.
	state.error = error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : error;
	EndDialog(dialog, IDCANCEL);
}

/**
 * \brief Fills the dialog controls from the edited copy.
 * \return TRUE, so the dialog manager sets the initial focus.
 */
BOOL on_init_dialog(gsl::strict_not_null<HWND> dialog, HWND, LPARAM param) noexcept {
	dialog_state &state{dialog_state_from_param(param)};
	SetLastError(ERROR_SUCCESS);
	if (SetWindowLongPtrW(dialog, DWLP_USER, param) == 0 and GetLastError() != ERROR_SUCCESS) {
		fail_dialog(dialog, state);
		return TRUE;
	}
	const output_configuration &edited_configuration_copy{state.edited_configuration_copy};

	const HWND video_format_combo{GetDlgItem(dialog, IDC_VIDEO_FORMAT_COMBO)};
	const HWND audio_bit_rate_combo{GetDlgItem(dialog, IDC_AUDIO_BIT_RATE_COMBO)};
	const HWND acceleration_check{GetDlgItem(dialog, IDC_ACCELERATION_CHECK)};
	const bool ok{
		video_format_combo != nullptr and audio_bit_rate_combo != nullptr and acceleration_check != nullptr and
		ComboBox_AddString(video_format_combo, L"H.264") >= 0 and
		ComboBox_AddString(video_format_combo, L"HEVC") >= 0 and
		ComboBox_AddString(audio_bit_rate_combo, L"96") >= 0 and
		ComboBox_AddString(audio_bit_rate_combo, L"128") >= 0 and
		ComboBox_AddString(audio_bit_rate_combo, L"160") >= 0 and
		ComboBox_AddString(audio_bit_rate_combo, L"192") >= 0 and
		ComboBox_SetCurSel(video_format_combo, edited_configuration_copy.prefers_hevc) != CB_ERR and
		SetDlgItemInt(dialog, IDC_VIDEO_QUALITY_EDIT, edited_configuration_copy.video_quality.value, FALSE) and
		ComboBox_SetCurSel(audio_bit_rate_combo, std::to_underlying(edited_configuration_copy.audio_bit_rate)) !=
			CB_ERR};
	if (not ok) {
		fail_dialog(dialog, state);
		return TRUE;
	}
	Button_SetCheck(acceleration_check, edited_configuration_copy.is_accelerated);

	return TRUE;
}

/**
 * \brief Handles OK, Cancel, and the reset button of the dialog.
 *
 * OK writes the controls back into the edited copy,
 * clamping the quality; reset restores the defaults in the
 * controls only. A missing control closes the dialog as
 * cancelled, so no partial edit is committed.
 */
void on_command(gsl::strict_not_null<HWND> dialog, int id, HWND, UINT) noexcept {
	dialog_state &state{dialog_state_from_dialog(dialog)};
	output_configuration &edited_configuration_copy{state.edited_configuration_copy};
	const HWND video_format_combo{GetDlgItem(dialog, IDC_VIDEO_FORMAT_COMBO)};
	const HWND audio_bit_rate_combo{GetDlgItem(dialog, IDC_AUDIO_BIT_RATE_COMBO)};
	const HWND acceleration_check{GetDlgItem(dialog, IDC_ACCELERATION_CHECK)};
	if (video_format_combo == nullptr or audio_bit_rate_combo == nullptr or acceleration_check == nullptr) {
		fail_dialog(dialog, state);
		return;
	}
	switch (id) {
	case IDRESET:
		if (MessageBoxW(dialog, L"全ての設定を初期化しますか？", L"設定値のリセット",
						MB_YESNO bitor MB_ICONWARNING bitor MB_DEFBUTTON2) == IDYES) {
			const bool ok{
				ComboBox_SetCurSel(video_format_combo, default_configuration.prefers_hevc) != CB_ERR and
				SetDlgItemInt(dialog, IDC_VIDEO_QUALITY_EDIT, default_configuration.video_quality.value, FALSE) and
				ComboBox_SetCurSel(audio_bit_rate_combo, std::to_underlying(default_configuration.audio_bit_rate)) !=
					CB_ERR};
			if (not ok) {
				fail_dialog(dialog, state);
				break;
			}
			Button_SetCheck(acceleration_check, default_configuration.is_accelerated);
		}
		break;
	case IDOK: {
		const int video_format_selection{ComboBox_GetCurSel(video_format_combo)};
		if (video_format_selection != CB_ERR)
			edited_configuration_copy.prefers_hevc = video_format_selection == 1;
		BOOL quality_parsed{};
		const UINT quality{GetDlgItemInt(dialog, IDC_VIDEO_QUALITY_EDIT, &quality_parsed, FALSE)};
		if (quality_parsed)
			edited_configuration_copy.video_quality = media_types::video_quality_value{quality};
		const int bit_rate_selection{ComboBox_GetCurSel(audio_bit_rate_combo)};
		if (bit_rate_selection != CB_ERR)
			edited_configuration_copy.audio_bit_rate = static_cast<media_types::audio_bit_rate_choice>(
				std::clamp(bit_rate_selection, std::to_underlying(media_types::audio_bit_rate_choice::kbps_96),
						   std::to_underlying(media_types::audio_bit_rate_choice::kbps_192)));
	}
		edited_configuration_copy.is_accelerated = Button_GetCheck(acceleration_check) == BST_CHECKED;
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
INT_PTR CALLBACK config_dialog_proc(HWND dialog, UINT message, WPARAM w_param, LPARAM l_param) noexcept {
	switch (message) {
	case WM_INITDIALOG:
		// The return value itself directs focus handling for this
		// message; DWLP_MSGRESULT is not consulted.
		return HANDLE_WM_INITDIALOG(gsl::strict_not_null{dialog}, w_param, l_param, on_init_dialog);
	case WM_COMMAND:
		return SetDlgMsgResult(dialog, message,
							   HANDLE_WM_COMMAND(gsl::strict_not_null{dialog}, w_param, l_param, on_command));
	default:
		return FALSE;
	}
}

} // namespace

/**
 * \brief Implementation of configure::open_dialog; see the :configure
 * interface.
 */
bool open_dialog(output_configuration &config, gsl::strict_not_null<HWND> window,
				 gsl::strict_not_null<HINSTANCE> instance) {
	dialog_state state{config};
	const LPARAM edited_param{to_dialog_param(state)};
	const INT_PTR dialog_result{
		DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_CONFIGURATION), window, config_dialog_proc, edited_param)};
	THROW_LAST_ERROR_IF_MSG(dialog_result == -1, "Configuration dialog could not be shown");
	THROW_WIN32_IF_MSG(state.error, state.failed, "Configuration dialog control failure");
	if (dialog_result != IDOK)
		return false;
	config = state.edited_configuration_copy;
	return true;
}
} // namespace mfoutput::configure
