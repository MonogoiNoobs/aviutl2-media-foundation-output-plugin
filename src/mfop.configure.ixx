/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Interface of the :configure partition: settings and dialog.
 */

module;

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <gsl/gsl>

#include <aviutl2_sdk/plugin2.h>

export module mfop:configure;

import std;


namespace mfop::configure {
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

export {
	/**
	 * \brief Strongly typed keys naming the persisted settings.
	 *
	 * Each key selects the project-file parameter name and the default
	 * value at compile time; the underlying type is the stored type.
	 */
	enum struct video_quality: std::int32_t {};
	enum struct audio_bit_rate: std::int32_t {};
	enum struct is_hevc_preferable: bool {};
	enum struct is_accelerated: bool {};

	/**
	 * \brief Encoder settings shared by the dialog, persistence, and output.
	 *
	 * video_quality is a quality value from 1 to 100. audio_bit_rate is
	 * an index into the 96/128/160/192 kbps choices, not a bit rate
	 * itself. is_hevc_preferable selects HEVC over H.264 for MP4.
	 * is_accelerated enables the D3D11 hardware transform path.
	 */
	struct output_configuration {
		std::underlying_type<video_quality>::type video_quality{ 70 };
		std::underlying_type<audio_bit_rate>::type audio_bit_rate{ std::to_underlying(audio_bit_rates::kbps_192) };
		std::underlying_type<is_hevc_preferable>::type is_hevc_preferable{ false };
		std::underlying_type<is_accelerated>::type is_accelerated{ false };
	};

	/**
	 * \brief Shows the modal configuration dialog.
	 *
	 * Edits a copy of \p config and commits it on OK; Cancel discards
	 * the copy and the reset button restores the defaults in the
	 * controls.
	 * \param config Configuration to edit.
	 * \param window Owner window of the dialog.
	 * \param instance Module instance holding the dialog resource.
	 */
	void open_dialog(
		output_configuration& config,
		gsl::strict_not_null<HWND> window,
		gsl::strict_not_null<HINSTANCE> instance
	);

	/**
	 * \brief Loads the settings from the project file into \p config.
	 *
	 * Missing or unparsable values fall back to the defaults, and every
	 * value is clamped or normalized into range, so a hand-edited or
	 * corrupted project file cannot put the dialog or the encoder into
	 * an out-of-range state.
	 * \param config Configuration to fill.
	 * \param project_file Host project-file accessor.
	 */
	void load(output_configuration& config, PROJECT_FILE const& project_file) noexcept;
	/**
	 * \brief Stores \p config into the project file.
	 * \param config Configuration to store.
	 * \param project_file Host project-file accessor.
	 * \return Always true; the host accessor reports no failure.
	 */
	bool store(const output_configuration& config, PROJECT_FILE const& project_file) noexcept;
}
}

