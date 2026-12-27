/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Interface of the :core partition: the output entry point.
 */

module;

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <aviutl2_sdk/logger2.h>
#include <aviutl2_sdk/output2.h>

export module mfop:core;

import std;
import :configure;

namespace mfop {

export {
	/**
	 * \brief Writes the whole output file described by \p output_info.
	 *
	 * Interprets the request once, encodes through a Media Foundation
	 * sink writer with samples interleaved by timestamp, finalizes, and
	 * relocates the moov box for MP4 output. Nothing throws out of this
	 * function: failures are logged and reported as false.
	 *
	 * \param output_info Host-provided output description and callbacks; only
	 *            borrowed for the duration of the call.
	 * \param configuration Encoder settings chosen in the dialog.
	 * \param logger Host logger for progress and error messages.
	 * \return True when the file was written and finalized.
	 */
	bool output_file(
		const OUTPUT_INFO& output_info,
		const configure::output_configuration& configuration,
		LOG_HANDLE& logger
	) noexcept;
}

}
