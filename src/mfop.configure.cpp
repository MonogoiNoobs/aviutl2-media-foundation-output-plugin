/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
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

#include "aviutl2_sdk/plugin2.h"

#include <gsl/pointers>

#define HANDLE_DIALOG_MSG(hwnd, message, fn) \
	case (message): return SetDlgMsgResult(dialog, message, HANDLE_##message((hwnd), (wParam), (lParam), (fn)))

#pragma warning(pop)

module mfop;

import :configure;

import std;

using namespace std;

namespace mfop {
	namespace configure {
		namespace keys {
			constexpr auto video_quality{ "MFOutput: Video quality" };
			constexpr auto audio_bit_rate{ "MFOutput: Audio bit rate" };
			constexpr auto is_accelerated{ "MFOutput: Is hardware acceleration used?" };
			constexpr auto is_hevc_preferable{ "MFOutput: Is HEVC preferable?" };
		}

		enum struct audio_bit_rates {
			kbps_96,
			kbps_128,
			kbps_160,
			kbps_192
		};

		template<typename Key>
		int32_t consteval get_default() noexcept {
			if (same_as<Key, video_quality>)		return 70;
			if (same_as<Key, audio_bit_rate>)		return to_underlying(audio_bit_rates::kbps_192);
			if (same_as<Key, is_accelerated>)		return BST_UNCHECKED;

			if (same_as<Key, is_hevc_preferable>)	return FALSE;

			unreachable();
		}

		static output_configuration g_temp{
			get_default<video_quality>(),
			get_default<audio_bit_rate>(),
			get_default<is_hevc_preferable>(),
			get_default<is_accelerated>()
		};

		constexpr output_configuration& load(const PROJECT_FILE& project_file) noexcept {
			auto vq{ project_file.get_param_string(keys::video_quality) };
			g_temp.video_quality = vq
				? stoi(vq)
				: get_default<video_quality>();

			auto br{ project_file.get_param_string(keys::audio_bit_rate) };
			g_temp.audio_bit_rate = br
				? stoi(br)
				: get_default<audio_bit_rate>();

			auto accel{ project_file.get_param_string(keys::is_accelerated) };
			g_temp.is_accelerated = accel
				? stoi(accel) == BST_CHECKED
				: get_default<is_accelerated>();

			auto hevc{ project_file.get_param_string(keys::is_hevc_preferable) };
			g_temp.is_hevc_preferable = hevc
				? stoi(hevc) == TRUE
				: get_default<is_hevc_preferable>();

			return g_temp;
		}

		constexpr bool store(const PROJECT_FILE& project_file) noexcept {
			project_file.set_param_string(keys::video_quality, to_string(g_temp.video_quality).data());
			project_file.set_param_string(keys::audio_bit_rate, to_string(g_temp.audio_bit_rate).data());
			project_file.set_param_string(keys::is_accelerated, g_temp.is_accelerated ? "1" : "0");
			project_file.set_param_string(keys::is_hevc_preferable, g_temp.is_hevc_preferable ? "1" : "0");
			return true;
		}

		constexpr auto on_init_dialog(gsl::not_null<HWND> dialog, HWND, intptr_t) noexcept {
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

		constexpr auto on_command(gsl::not_null<HWND> dialog, int32_t id, HWND, uint32_t) noexcept {
			switch (id) {
			case IDNO:
				if (cmp_equal(MessageBox(dialog, _T("全ての設定を初期化しますか？"), _T("設定値のリセット"), MB_YESNO bitor MB_ICONWARNING), IDYES)) {
					ComboBox_SetCurSel(GetDlgItem(dialog, IDC_COMBO2), get_default<is_hevc_preferable>());
					SetDlgItemInt(dialog, IDC_EDIT1, get_default<video_quality>(), false);
					ComboBox_SetCurSel(GetDlgItem(dialog, IDC_COMBO1), get_default<audio_bit_rate>());
					Button_SetCheck(GetDlgItem(dialog, IDC_CHECK1), get_default<is_accelerated>());
				}
				break;
			case IDOK:
				g_temp.is_hevc_preferable = ComboBox_GetCurSel(GetDlgItem(dialog, IDC_COMBO2));
				g_temp.video_quality = clamp(GetDlgItemInt(dialog, IDC_EDIT1, nullptr, false), 1u, 100u);

				g_temp.audio_bit_rate = ComboBox_GetCurSel(GetDlgItem(dialog, IDC_COMBO1));
				g_temp.is_accelerated = Button_GetCheck(GetDlgItem(dialog, IDC_CHECK1));
				[[fallthrough]];
			case IDCANCEL:
			default:
				EndDialog(dialog, id);
				break;
			}
		}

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

		constexpr void open_dialog(
			gsl::not_null<HWND> window,
			gsl::not_null<HINSTANCE> instance
		) noexcept {
			DialogBox(instance, MAKEINTRESOURCE(IDD_DIALOG1), window, config_dialog_proc);
		}
	}
}
