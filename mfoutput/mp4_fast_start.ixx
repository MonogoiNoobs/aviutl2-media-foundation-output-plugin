/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Interface of the mfoutput.mp4_fast_start module.
 */

export module mfoutput.mp4_fast_start;

import std;

namespace mfoutput::mp4_fast_start {

export {
	/**
	 * \brief Moves the moov box before mdat so playback can start early.
	 *
	 * Rewrites the file through a temporary copy with the stco/co64
	 * chunk offsets shifted by the size of moov, then swaps it into
	 * place keeping a backup until the swap succeeds.
	 * \param path The MP4 file to rewrite in place.
	 * \return True when the file is fast-start afterwards, including
	 *         when it already was. On failure the original file is
	 *         left untouched.
	 */
	bool relocate_moov_before_mdat(const std::filesystem::path &path) noexcept;
}

} // namespace mfoutput::mp4_fast_start
