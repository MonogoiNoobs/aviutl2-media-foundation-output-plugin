/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Primary module interface of MFOutput.
 */

/**
 * \brief The public partitions are re-exported; :mp4_fast_start stays
 * internal to the module and is only imported for the implementation.
 */
export module mfop;
export import :core;
export import :configure;
import :mp4_fast_start;
