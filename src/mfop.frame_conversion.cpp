/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Implementation of the mfop.frame_conversion module.
 */

module;

#pragma warning(push)
#pragma warning(disable: 26812)
#include <CppCoreCheck/Warnings.h>
#pragma warning(pop)

#define NOMINMAX
#include <mfapi.h>
#include <mfidl.h>

#include <gsl/narrow>
#include <gsl/pointers>
#include <gsl/span>

#include <immintrin.h>

#pragma warning(push)
#pragma warning(disable: ALL_CPPCORECHECK_WARNINGS)
#pragma warning(disable: 26433 26434 26456 28182)
#include <wil/com.h>
#include <wil/resource.h>
#include <wil/stl.h>
#pragma warning(pop)

#include <ranges>

#pragma comment(lib, "Mfplat")

module mfop.frame_conversion;

import std;

using namespace std;
using namespace wil;

namespace mfop::frame_conversion {

/**
 * \brief Views \p size bytes at \p begin as a writable byte span.
 *
 * The caller guarantees the storage is alive and that large; this
 * only starts the byte lifetimes for the span.
 */
writable_byte_span to_byte_span(gsl::strict_not_null<void*> begin, size_t size) {
	unsigned char* ptr{ start_lifetime_as_array<unsigned char>(begin, size) };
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
void deinterleave_row(
	gsl::strict_not_null<const unsigned char* __restrict> src_row,
	gsl::strict_not_null<unsigned char* __restrict> dest_row,
	size_t width,
	size_t offset
) {
	const __m128i mask{ _mm_setr_epi8(
		gsl::narrow<char>(offset + 0), gsl::narrow<char>(offset + 2),
		gsl::narrow<char>(offset + 4), gsl::narrow<char>(offset + 6),
		gsl::narrow<char>(offset + 8), gsl::narrow<char>(offset + 10),
		gsl::narrow<char>(offset + 12), gsl::narrow<char>(offset + 14),
		-1, -1, -1, -1, -1, -1, -1, -1
	) };

	size_t x{};
	for (; x + 16 <= width; x += 16) {
		[[gsl::suppress("bounds.1", justification: "SIMD deinterleave walks the row in 16-pixel steps bounded by the width")]]
		[[gsl::suppress("type.1", justification: "SIMD load reinterprets row bytes as a vector")]]
		const __m128i first{ _mm_loadu_si128(reinterpret_cast<const __m128i*>(src_row.get() + 2 * x)) };
		[[gsl::suppress("bounds.1", justification: "SIMD deinterleave walks the row in 16-pixel steps bounded by the width")]]
		[[gsl::suppress("type.1", justification: "SIMD load reinterprets row bytes as a vector")]]
		const __m128i second{ _mm_loadu_si128(reinterpret_cast<const __m128i*>(src_row.get() + 2 * x + 16)) };
		const __m128i packed{ _mm_unpacklo_epi64(
			_mm_shuffle_epi8(first, mask),
			_mm_shuffle_epi8(second, mask)
		) };
		[[gsl::suppress("bounds.1", justification: "SIMD deinterleave walks the row in 16-pixel steps bounded by the width")]]
		[[gsl::suppress("type.1", justification: "SIMD store reinterprets the destination row as a vector")]]
		_mm_storeu_si128(reinterpret_cast<__m128i*>(dest_row.get() + x), packed);
	}
	for (; x < width; ++x)
		[[gsl::suppress("bounds.1", justification: "Scalar tail of the deinterleave, bounded by the width")]]
		dest_row.get()[x] = src_row.get()[2 * x + offset];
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
	com_ptr<IMF2DBuffer2> video_2d_buffer{ com_query<IMF2DBuffer2>(&buffer) };

	unsigned char* scanline{};
	unsigned char* buffer_begin{};
	long stride{};
	unsigned long buffer_size{};

	THROW_IF_FAILED(video_2d_buffer->Lock2DSize(MF2DBuffer_LockFlags_Write, &scanline, &stride, &buffer_begin, &buffer_size));
	auto defer{ scope_exit([&] { THROW_IF_FAILED(video_2d_buffer->Unlock2D()); }) };

	const size_t w{ size.width };
	const size_t h{ size.height };
	if (w == 0 or h == 0 or pixels.size() != 2uz * w * h or (is_nv12 and (w % 2 != 0 or h % 2 != 0)))
		throw invalid_argument{ "Frame size does not match the format" };

	[[gsl::suppress("type.1", justification: "Buffer extent is checked by address arithmetic on the locked 2D buffer")]]
	const intptr_t buffer_begin_addr{ reinterpret_cast<intptr_t>(buffer_begin) };
	const intptr_t buffer_end_addr{ buffer_begin_addr + buffer_size };

	// The NV12 conversion and the packed copy write planes directly,
	// so check every plane extent before handing over.
	// The buffer is allocated from our own YUY2/NV12 media type, so
	// the stride is positive; bottom-up layouts are RGB territory.
	using plane_view = mdspan<unsigned char, dextents<size_t, 2>, layout_stride>;
	auto checked_plane{ [&](size_t row_bytes, size_t rows, size_t dest_row_offset) -> plane_view {
		if (cmp_less(stride, row_bytes))
			throw invalid_argument{ "2D buffer stride is not a positive row stride" };

		[[gsl::suppress("type.1", justification: "Plane extent is checked by address arithmetic before direct writes")]]
		const intptr_t first_row{ reinterpret_cast<intptr_t>(scanline) + gsl::narrow<intptr_t>(dest_row_offset) * stride };
		const intptr_t high{ first_row + gsl::narrow<intptr_t>(rows - 1) * stride + gsl::narrow<intptr_t>(row_bytes) };
		if (first_row < buffer_begin_addr or high > buffer_end_addr)
			throw out_of_range{ "2D buffer is smaller than the frame" };

		[[gsl::suppress("type.1", justification: "Converting the checked plane address back to a byte pointer")]]
		return plane_view{
			reinterpret_cast<unsigned char*>(first_row),
			layout_stride::mapping{
				dextents<size_t, 2>{ rows, row_bytes },
				array<ptrdiff_t, 2>{ stride, 1 }
			}
		};
	} };

	auto copy_plane{ [&](byte_span src, size_t row_bytes, size_t rows, size_t dest_row_offset) -> void {
		if (src.size() != row_bytes * rows)
			throw invalid_argument{ "Plane size does not match its dimensions" };

		const plane_view dest{ checked_plane(row_bytes, rows, dest_row_offset) };
		const mdspan<const unsigned char, dextents<size_t, 2>> src_view{
			src.data(), rows, row_bytes
		};
		for (const size_t y : views::iota(0uz, rows))
			ranges::copy(
				gsl::span{ &src_view[y, 0], row_bytes },
				&dest[y, 0]
			);
	} };

	if (is_nv12) {
		// Convert YUY2 straight into the locked NV12 planes instead of
		// building an intermediate frame and copying it over.
		const mdspan<const unsigned char, dextents<size_t, 2>> src{
			pixels.data(), h, 2 * w
		};

		// Y plane: every other byte of the YUY2 frame.
		const plane_view y_plane{ checked_plane(w, h, 0) };
		for (const size_t y : views::iota(0uz, h))
			deinterleave_row(
				gsl::make_strict_not_null<const unsigned char* __restrict>(&src[y, 0]),
				gsl::make_strict_not_null<unsigned char* __restrict>(&y_plane[y, 0]),
				w,
				0
			);

		// UV plane: the remaining bytes of the even rows, interleaved
		// U/V, which is exactly the odd bytes in order.
		const plane_view uv_plane{ checked_plane(w, h / 2, h) };
		for (const size_t y : views::iota(0uz, h / 2))
			deinterleave_row(
				gsl::make_strict_not_null<const unsigned char* __restrict>(&src[2 * y, 0]),
				gsl::make_strict_not_null<unsigned char* __restrict>(&uv_plane[y, 0]),
				w,
				1
			);
	} else {
		copy_plane(pixels, 2 * w, h, 0);
	}

	// MSDN's a bald-faced liar and seriously values redundancy.
	unsigned long contiguous_length{};
	THROW_IF_FAILED(video_2d_buffer->GetContiguousLength(&contiguous_length));

	THROW_IF_FAILED(buffer.SetCurrentLength(contiguous_length));
}

/**
 * \brief Copies PCM bytes into the locked media buffer.
 */
void copy_wave(IMFMediaBuffer& buffer, byte_span pcm) {
	unsigned char* buffer_begin{};
	unsigned long buffer_size{};

	// Despite Lock2DSize, the 3rd arg set null, but MSDN says it's OK.
	THROW_IF_FAILED(buffer.Lock(&buffer_begin, &buffer_size, nullptr));
	auto defer{ scope_exit([&] { buffer.Unlock(); }) };

	if (buffer_size < pcm.size())
		throw out_of_range{ "Audio buffer is smaller than the sample" };

	const gsl::strict_not_null<unsigned char*> buffer_begin_not_null{ buffer_begin };
	const writable_byte_span dest{ to_byte_span(buffer_begin_not_null, buffer_size) };

	ranges::copy(pcm, dest.begin());

	THROW_IF_FAILED(buffer.SetCurrentLength(gsl::narrow<unsigned long>(pcm.size())));
}

}
