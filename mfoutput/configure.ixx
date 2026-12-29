/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Interface of the :configure partition: settings and dialog.
 */

module;

#include <Windows.h>

#include <gsl/pointers>

#include <aviutl2_sdk/plugin2.h>

export module mfoutput:configure;

import std;

import mfoutput.media_types;

namespace mfoutput::configure {

export {
	/**
	 * \brief Strongly typed keys naming the persisted settings.
	 *
	 * Each key selects the project-file parameter name and the default
	 * value at compile time; the underlying type is the stored type.
	 */
	enum struct video_quality : std::int32_t {};
	enum struct audio_bit_rate : std::int32_t {};
	enum struct prefers_hevc : bool {};
	enum struct is_accelerated : bool {};

	/**
	 * \brief Encoder settings shared by the dialog, persistence, and output.
	 *
	 * video_quality is a quality value from 1 to 100. audio_bit_rate
	 * selects one of the 96/128/160/192 kbps choices.
	 * prefers_hevc selects HEVC over H.264 for MP4.
	 * is_accelerated enables the D3D11 hardware transform path.
	 */
	struct output_configuration {
		media_types::video_quality_value video_quality{70};
		media_types::audio_bit_rate_choice audio_bit_rate{media_types::audio_bit_rate_choice::kbps_192};
		std::underlying_type<prefers_hevc>::type prefers_hevc{false};
		std::underlying_type<is_accelerated>::type is_accelerated{false};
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
	 * \return True when the edited copy was committed (OK), false
	 *         when it was discarded (Cancel).
	 * \throws std::system_error When the dialog cannot be shown or a
	 *         dialog control fails; Cancel is not an error.
	 */
	bool open_dialog(output_configuration &config, gsl::strict_not_null<HWND> window,
					 gsl::strict_not_null<HINSTANCE> instance);

	/**
	 * \brief Loads the settings from the project file into \p config.
	 *
	 * The persisted keys and defaults are "MFOutput: Video quality"
	 * (70), "MFOutput: Audio bit rate" (the 192 kbps choice index),
	 * "MFOutput: Is HEVC preferable?" (0), and "MFOutput: Is hardware
	 * acceleration used?" (0), each stored as a decimal string. A
	 * missing or unparsable value falls back to its default, and a
	 * parsed value is clamped into range (quality 1 to 100, bit-rate
	 * index 0 to 3, flags 0 to 1), so a hand-edited or corrupted
	 * project file cannot put the dialog or the encoder into an
	 * out-of-range state.
	 * \param config Configuration to fill.
	 * \param project_file Host project-file accessor.
	 */
	void load(output_configuration &config, PROJECT_FILE const &project_file);
	/**
	 * \brief Stores \p config into the project file under the same
	 * keys load reads, as decimal strings.
	 * \param config Configuration to store.
	 * \param project_file Host project-file accessor.
	 */
	void store(const output_configuration &config, PROJECT_FILE &project_file);
}
} // namespace mfoutput::configure
