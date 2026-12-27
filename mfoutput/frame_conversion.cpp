/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Implementation of the mfoutput.frame_conversion module.
 */

module;

#define NOMINMAX
#include <mfobjects.h>

#include <gsl/gsl>

#include <wil/com.h>
#include <wil/resource.h>
#include <wil/result_macros.h>

#include <ranges>

#pragma comment(lib, "Mfplat")

module mfoutput.frame_conversion;

import std;


namespace mfoutput::frame_conversion {

/**
 * \brief Views \p size bytes at \p begin as a writable byte span.
 *
 * The caller guarantees the storage is alive and that large; this
 * only starts the byte lifetimes for the span.
 */
writable_byte_span to_byte_span(gsl::strict_not_null<void*> begin, std::size_t size) {
	unsigned char* ptr{ std::start_lifetime_as_array<unsigned char>(begin, size) };
	return { ptr, size };
}

/**
 * \brief Deinterleaves one YUY2 row into a plane row.
 *
 * Takes the bytes at \p offset (0 for Y, 1 for UV) from each pixel.
 * The auto-vectorizer refuses the strided access (reason 1203), so
 * shuffle explicitly: two 16-byte loads hold 16 pixels, and PSHUFB
 * gathers the wanted bytes into the low half of each.
 */
__declspec(noalias) void deinterleave_row(
	gsl::strict_not_null<const unsigned char* __restrict> src_row,
	gsl::strict_not_null<unsigned char* __restrict> dest_row,
	std::size_t width,
	std::size_t offset
) {
	const __m128i mask{ _mm_setr_epi8(
		gsl::narrow<char>(offset + 0), gsl::narrow<char>(offset + 2),
		gsl::narrow<char>(offset + 4), gsl::narrow<char>(offset + 6),
		gsl::narrow<char>(offset + 8), gsl::narrow<char>(offset + 10),
		gsl::narrow<char>(offset + 12), gsl::narrow<char>(offset + 14),
		-1, -1, -1, -1, -1, -1, -1, -1
	) };

	std::size_t column{};
	for (; column + 16 <= width; column += 16) {
		[[gsl::suppress("bounds.1", justification: "SIMD deinterleave walks the row in 16-pixel steps bounded by the width")]]
		[[gsl::suppress("type.1", justification: "SIMD load reinterprets row bytes as a vector")]]
		const __m128i first{ _mm_loadu_si128(reinterpret_cast<const __m128i*>(src_row.get() + 2 * column)) };
		[[gsl::suppress("bounds.1", justification: "SIMD deinterleave walks the row in 16-pixel steps bounded by the width")]]
		[[gsl::suppress("type.1", justification: "SIMD load reinterprets row bytes as a vector")]]
		const __m128i second{ _mm_loadu_si128(reinterpret_cast<const __m128i*>(src_row.get() + 2 * column + 16)) };
		const __m128i packed{ _mm_unpacklo_epi64(
			_mm_shuffle_epi8(first, mask),
			_mm_shuffle_epi8(second, mask)
		) };
		[[gsl::suppress("bounds.1", justification: "SIMD deinterleave walks the row in 16-pixel steps bounded by the width")]]
		[[gsl::suppress("type.1", justification: "SIMD store reinterprets the destination row as a vector")]]
		_mm_storeu_si128(reinterpret_cast<__m128i*>(dest_row.get() + column), packed);
	}
	for (; column < width; ++column)
		[[gsl::suppress("bounds.1", justification: "Scalar tail of the deinterleave, bounded by the width")]]
	dest_row.get()[column] = src_row.get()[2 * column + offset];
}

/**
 * \brief Copies one YUY2 frame into the locked 2D buffer.
 *
 * For NV12 the frame is deinterleaved straight into the Y and UV
 * planes with SIMD shuffles; otherwise the packed plane is
 * copied row by row. Every plane extent is checked against the locked
 * buffer before writing.
 * \throws invalid_argument On a size mismatch.
 * \throws out_of_range When a plane would leave
 *         the locked buffer.
 */
void copy_frame(frame_size size, IMFMediaBuffer& buffer, byte_span pixels, bool is_nv12) {
	wil::com_ptr<IMF2DBuffer2> video_2d_buffer{ wil::com_query<IMF2DBuffer2>(&buffer) };

	BYTE* scanline{};
	BYTE* buffer_begin{};
	LONG stride{};
	DWORD buffer_size{};

	THROW_IF_FAILED(video_2d_buffer->Lock2DSize(MF2DBuffer_LockFlags_Write, &scanline, &stride, &buffer_begin, &buffer_size));
	auto defer{ wil::scope_exit([&] { THROW_IF_FAILED(video_2d_buffer->Unlock2D()); }) };

	const std::size_t width{ size.width };
	const std::size_t height{ size.height };
	if (width == 0 or height == 0 or pixels.size() != 2uz * width * height or (is_nv12 and (width % 2 != 0 or height % 2 != 0)))
		throw std::invalid_argument{ "Frame size does not match the format" };

	[[gsl::suppress("type.1", justification: "Buffer extent is checked by address arithmetic on the locked 2D buffer")]]
	const intptr_t buffer_begin_addr{ reinterpret_cast<intptr_t>(buffer_begin) };
	const intptr_t buffer_end_addr{ buffer_begin_addr + buffer_size };

	// The NV12 conversion and the packed copy write planes directly,
	// so check every plane extent before handing over.
	// The buffer is allocated from our own YUY2/NV12 media type, so
	// the stride is positive; bottom-up layouts are RGB territory.
	using plane_view = std::mdspan<unsigned char, std::dextents<std::size_t, 2>, std::layout_stride>;
	auto checked_plane{ [&](std::size_t row_bytes, std::size_t rows, std::size_t dest_row_offset) -> plane_view {
		if (std::cmp_less(stride, row_bytes))
			throw std::invalid_argument{ "2D buffer stride is not a positive row stride" };

		[[gsl::suppress("type.1", justification: "Plane extent is checked by address arithmetic before direct writes")]]
		const intptr_t first_row{ reinterpret_cast<intptr_t>(scanline) + gsl::narrow<intptr_t>(dest_row_offset) * stride };
		const intptr_t high{ first_row + gsl::narrow<intptr_t>(rows - 1) * stride + gsl::narrow<intptr_t>(row_bytes) };
		if (first_row < buffer_begin_addr or high > buffer_end_addr)
			throw std::out_of_range{ "2D buffer is smaller than the frame" };

		[[gsl::suppress("type.1", justification: "Converting the checked plane address back to a byte pointer")]]
		return plane_view{
			reinterpret_cast<unsigned char*>(first_row),
			std::layout_stride::mapping{
				std::dextents<std::size_t, 2>{ rows, row_bytes },
				std::array<std::ptrdiff_t, 2>{ stride, 1 }
			}
		};
	} };

	auto copy_plane{ [&](byte_span src, std::size_t row_bytes, std::size_t rows, std::size_t dest_row_offset) -> void {
		if (src.size() != row_bytes * rows)
			throw std::invalid_argument{ "Plane size does not match its dimensions" };

		const plane_view dest{ checked_plane(row_bytes, rows, dest_row_offset) };
		const std::mdspan<const unsigned char, std::dextents<std::size_t, 2>> src_view{
			src.data(), rows, row_bytes
		};
		for (const std::size_t row : std::views::iota(0uz, rows))
			std::ranges::copy(
				gsl::span{ &src_view[row, 0], row_bytes },
				&dest[row, 0]
			);
	} };

	if (is_nv12) {
		// Convert YUY2 straight into the locked NV12 planes instead of
		// building an intermediate frame and copying it over.
		const std::mdspan<const unsigned char, std::dextents<std::size_t, 2>> src{
			pixels.data(), height, 2 * width
		};

		// Y plane: every other byte of the YUY2 frame.
		const plane_view y_plane{ checked_plane(width, height, 0) };
		for (const std::size_t row : std::views::iota(0uz, height))
			deinterleave_row(
				gsl::make_strict_not_null<const unsigned char* __restrict>(&src[row, 0]),
				gsl::make_strict_not_null<unsigned char* __restrict>(&y_plane[row, 0]),
				width,
				0
			);

		// UV plane: the remaining bytes of the even rows, interleaved
		// U/V, which is exactly the odd bytes in order.
		const plane_view uv_plane{ checked_plane(width, height / 2, height) };
		for (const std::size_t row : std::views::iota(0uz, height / 2))
			deinterleave_row(
				gsl::make_strict_not_null<const unsigned char* __restrict>(&src[2 * row, 0]),
				gsl::make_strict_not_null<unsigned char* __restrict>(&uv_plane[row, 0]),
				width,
				1
			);
	} else {
		copy_plane(pixels, 2 * width, height, 0);
	}

	// MSDN's a bald-faced liar and seriously values redundancy.
	DWORD contiguous_length{};
	THROW_IF_FAILED(video_2d_buffer->GetContiguousLength(&contiguous_length));

	THROW_IF_FAILED(buffer.SetCurrentLength(contiguous_length));
}

/**
 * \brief Copies PCM bytes into the locked media buffer.
 */
void copy_wave(IMFMediaBuffer& buffer, byte_span pcm) {
	BYTE* buffer_begin{};
	DWORD buffer_size{};

	// Despite Lock2DSize, the 3rd arg set null, but MSDN says it's OK.
	THROW_IF_FAILED(buffer.Lock(&buffer_begin, &buffer_size, nullptr));
	auto defer{ wil::scope_exit([&] { buffer.Unlock(); }) };

	if (buffer_size < pcm.size())
		throw std::out_of_range{ "Audio buffer is smaller than the sample" };

	const gsl::strict_not_null<BYTE*> buffer_begin_not_null{ buffer_begin };
	const writable_byte_span dest{ to_byte_span(buffer_begin_not_null, buffer_size) };

	std::ranges::copy(pcm, dest.begin());

	THROW_IF_FAILED(buffer.SetCurrentLength(gsl::narrow<DWORD>(pcm.size())));
}

}
