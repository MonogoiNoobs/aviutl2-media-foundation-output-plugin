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

#include <gsl/pointers>

#include "aviutl2_sdk/plugin2.h"

export module mfop:configure;

import std;

using namespace std;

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
	 * \brief Shows the modal configuration dialog.
	 *
	 * Edits a copy of the shared configuration and commits it on OK;
	 * Cancel discards the copy and the reset button restores the
	 * defaults in the controls.
	 * \param window Owner window of the dialog.
	 * \param instance Module instance holding the dialog resource.
	 */
	void open_dialog(gsl::strict_not_null<HWND> window, gsl::strict_not_null <HINSTANCE> instance);

	/**
	 * \brief Strongly typed keys naming the persisted settings.
	 *
	 * Each key selects the project-file parameter name and the default
	 * value at compile time; the underlying type is the stored type.
	 */
	enum struct video_quality: int32_t {};
	enum struct audio_bit_rate: int32_t {};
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
		underlying_type<video_quality>::type video_quality{ 70 };
		underlying_type<audio_bit_rate>::type audio_bit_rate{ to_underlying(audio_bit_rates::kbps_192) };
		underlying_type<is_hevc_preferable>::type is_hevc_preferable{ false };
		underlying_type<is_accelerated>::type is_accelerated{ false };
	};

	/**
	 * \brief Loads the settings from the project file.
	 *
	 * Missing or unparsable values fall back to the defaults, and every
	 * value is clamped or normalized into range, so a hand-edited or
	 * corrupted project file cannot put the dialog or the encoder into
	 * an out-of-range state.
	 * \param project_file Host project-file accessor.
	 * \return The shared configuration, valid until the next load or
	 *         dialog edit.
	 */
	output_configuration& load(PROJECT_FILE const& project_file) noexcept;
	/**
	 * \brief Stores the shared configuration into the project file.
	 * \param project_file Host project-file accessor.
	 * \return Always true; the host accessor reports no failure.
	 */
	bool store(PROJECT_FILE const& project_file) noexcept;
}
}

