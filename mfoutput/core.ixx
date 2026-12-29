/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Interface of the :core partition: the output entry point.
 *
 * Importers must include the AviUtl2 SDK headers
 * (<aviutl2_sdk/output2.h> and <aviutl2_sdk/logger2.h>) themselves:
 * OUTPUT_INFO and LOG_HANDLE come from the global module fragment
 * and are not re-exported.
 */

module;

#include <Windows.h>

#include <aviutl2_sdk/logger2.h>
#include <aviutl2_sdk/output2.h>

export module mfoutput:core;

import std;
import :configure;

namespace mfoutput {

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
	 *            Non-const because the SDK callbacks take LOG_HANDLE*.
	 * \return True when the file was written and finalized.
	 */
	bool output_file(const OUTPUT_INFO &output_info, const configure::output_configuration &configuration,
					 LOG_HANDLE &logger) noexcept;
}

} // namespace mfoutput
