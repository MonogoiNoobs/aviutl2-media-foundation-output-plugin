/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 */

module;

#include "aviutl2_sdk/logger2.h"
#include "aviutl2_sdk/output2.h"

export module mfop:core;

import std;
import :configure;

namespace mfop {

export {
	bool output_file(
		const OUTPUT_INFO& oip,
		const configure::output_configuration& configuration,
		LOG_HANDLE& logger
	) noexcept;
}

}
