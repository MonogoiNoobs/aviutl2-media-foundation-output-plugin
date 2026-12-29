/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Interface of the mfoutput.frame_conversion module.
 */

module;

#include <mfobjects.h>

#include <gsl/gsl>

export module mfoutput.frame_conversion;

import std;

namespace mfoutput::frame_conversion {

export {
	using writable_byte_span = gsl::span<unsigned char>;
	using byte_span = gsl::span<const unsigned char>;

	/**
	 * \brief Destination buffer layout for copy_frame: packed YUY2,
	 * or NV12 planes the YUY2 frame is deinterleaved into.
	 */
	enum struct pixel_format { yuy2, nv12 };

	/**
	 * \brief Video frame size in pixels.
	 */
	struct frame_size {
		std::uint32_t width;
		std::uint32_t height;
	};

	/**
	 * \brief Views \p size bytes at \p begin as a writable byte span.
	 *
	 * The caller guarantees the storage is alive and that large; this
	 * only starts the byte lifetimes for the span.
	 */
	writable_byte_span to_byte_span(gsl::strict_not_null<void *> begin, std::size_t size);

	/**
	 * \brief Deinterleaves one YUY2 row into a plane row.
	 *
	 * Takes the bytes at \p offset (0 for Y, 1 for UV) from each pixel.
	 * \p src_row must hold 2 * \p width bytes and \p dest_row
	 * \p width bytes, and the two rows must not overlap.
	 * \throws invalid_argument On an empty row, an \p offset other
	 *         than 0 or 1, or overlapping rows.
	 * \throws overflow_error When 2 * \p width overflows.
	 */
	__declspec(noalias) __declspec(spectre(nomitigation)) void
	deinterleave_row(gsl::strict_not_null<const unsigned char *__restrict> src_row,
					 gsl::strict_not_null<unsigned char *__restrict> dest_row, std::size_t width, std::size_t offset);

	/**
	 * \brief Copies one YUY2 frame into the locked 2D buffer.
	 *
	 * For NV12 the frame is deinterleaved straight into the Y and UV
	 * planes with SIMD shuffles; otherwise the packed plane is
	 * copied row by row. Every plane extent is checked against the
	 * locked buffer before writing.
	 * \throws invalid_argument On an empty frame or a size mismatch.
	 * \throws out_of_range When a plane would leave
	 *         the locked buffer.
	 */
	void copy_frame(frame_size size, IMFMediaBuffer &buffer, byte_span pixels, pixel_format destination_format);

	/**
	 * \brief Copies PCM bytes into the locked media buffer.
	 * \throws out_of_range When the buffer is smaller than \p pcm.
	 */
	void copy_wave(IMFMediaBuffer &buffer, byte_span pcm);
}

} // namespace mfoutput::frame_conversion
