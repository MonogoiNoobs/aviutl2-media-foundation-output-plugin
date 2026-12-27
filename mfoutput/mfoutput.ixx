/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Primary module interface of MFOutput.
 */

/**
 * \brief The public partitions are re-exported. MP4 fast-start lives
 * in its own module, mfoutput.mp4_fast_start, so the tests can import it
 * without the rest of this module.
 */
export module mfoutput;
export import :core;
export import :configure;
