/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Interface of the mfop.frame_conversion module.
 */

module;

#include <mfobjects.h>

#include <gsl/pointers>
#include <gsl/span>

export module mfop.frame_conversion;

import std;

using namespace std;

namespace mfop::frame_conversion {

export {
	using writable_byte_span = gsl::span<unsigned char>;
	using byte_span = gsl::span<const unsigned char>;

	/**
	 * \brief Video frame size in pixels.
	 */
	struct frame_size {
		uint32_t width{};
		uint32_t height{};
	};

	/**
	 * \brief Views \p size bytes at \p begin as a writable byte span.
	 *
	 * The caller guarantees the storage is alive and that large; this
	 * only starts the byte lifetimes for the span.
	 */
	writable_byte_span to_byte_span(gsl::strict_not_null<void*> begin, size_t size);

	/**
	 * \brief Deinterleaves one YUY2 row into a plane row.
	 *
	 * Takes the bytes at \p offset (0 for Y, 1 for UV) from each pixel.
	 */
	__declspec(noalias) void deinterleave_row(
		gsl::strict_not_null<const unsigned char* __restrict> src_row,
		gsl::strict_not_null<unsigned char* __restrict> dest_row,
		size_t width,
		size_t offset
	);

	/**
	 * \brief Copies one YUY2 frame into the locked 2D buffer.
	 *
	 * For NV12 the frame is deinterleaved straight into the Y and UV
	 * planes with SIMD shuffles; otherwise the packed plane is
	 * copied row by row. Every plane extent is checked against the
	 * locked buffer before writing.
	 * \throws invalid_argument On a size mismatch.
	 * \throws out_of_range When a plane would leave
	 *         the locked buffer.
	 */
	void copy_frame(frame_size size, IMFMediaBuffer& buffer, byte_span pixels, bool is_nv12);

	/**
	 * \brief Copies PCM bytes into the locked media buffer.
	 * \throws out_of_range When the buffer is smaller than \p pcm.
	 */
	void copy_wave(IMFMediaBuffer& buffer, byte_span pcm);
}

}
