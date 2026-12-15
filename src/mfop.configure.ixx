/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 */

module;

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <gsl/pointers>

#include "aviutl2_sdk/plugin2.h"

export module mfop:configure;

import std;

namespace mfop::configure {
enum struct audio_bit_rates {
	kbps_96,
	kbps_128,
	kbps_160,
	kbps_192
};

export {
	constexpr void open_dialog(gsl::strict_not_null<HWND> window, gsl::strict_not_null <HINSTANCE> instance);

	enum struct video_quality: std::int32_t {};
	enum struct audio_bit_rate: std::int32_t {};
	enum struct is_hevc_preferable: bool {};
	enum struct is_accelerated: bool {};

	struct output_configuration {
		std::underlying_type<video_quality>::type video_quality{ 70 };
		std::underlying_type<audio_bit_rate>::type audio_bit_rate{ std::to_underlying(audio_bit_rates::kbps_192) };
		std::underlying_type<is_hevc_preferable>::type is_hevc_preferable{ false };
		std::underlying_type<is_accelerated>::type is_accelerated{ false };
	};

	output_configuration constexpr& load(PROJECT_FILE const& project_file);
	constexpr bool store(PROJECT_FILE const& project_file);
}
}

