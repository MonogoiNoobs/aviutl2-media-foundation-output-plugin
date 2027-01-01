/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Implementation of the mfoutput.frame_conversion module.
 */

module;

#include <mfobjects.h>

#include <gsl/gsl>

#include <wil/com.h>
#include <wil/resource.h>
#include <wil/result_macros.h>
#include <wil/safecast.h>

#pragma comment(lib, "Mfplat")

module mfoutput.frame_conversion;

import std;

namespace mfoutput::frame_conversion {

namespace {

/** \brief RAII call of IMF2DBuffer2::Unlock2D for a locked frame buffer. */
using unique_2d_buffer_unlock_call =
	wil::unique_com_call<IMF2DBuffer2, decltype(&IMF2DBuffer2::Unlock2D), &IMF2DBuffer2::Unlock2D>;

/** \brief RAII call of IMFMediaBuffer::Unlock for a locked audio buffer. */
using unique_media_buffer_unlock_call =
	wil::unique_com_call<IMFMediaBuffer, decltype(&IMFMediaBuffer::Unlock), &IMFMediaBuffer::Unlock>;

/**
 * \brief The sum of two sizes, rejecting overflow.
 *
 * Every size addition in this module goes through here, so the
 * overflow check lives in one place.
 * \throws overflow_error When the sum does not fit.
 */
std::size_t checked_add(std::size_t a, std::size_t b) {
	if (b > std::numeric_limits<std::size_t>::max() - a)
		throw std::overflow_error{"Frame size overflow"};
	return a + b;
}

/**
 * \brief The product of two sizes, rejecting overflow.
 *
 * Every size multiplication in this module goes through here, so
 * the overflow check lives in one place.
 * \throws overflow_error When the product does not fit.
 */
std::size_t checked_size(std::size_t a, std::size_t b) {
	if (a != 0 and b > std::numeric_limits<std::size_t>::max() / a)
		throw std::overflow_error{"Frame size overflow"};
	return a * b;
}

} // namespace

/**
 * \brief Implementation of to_byte_span; see the interface.
 */
writable_byte_span to_byte_span(gsl::strict_not_null<void *> begin, std::size_t size) {
	std::byte *ptr{std::start_lifetime_as_array<std::byte>(begin, size)};
	return {ptr, size};
}

/**
 * \brief Deinterleaves one YUY2 row into a plane row.
 *
 * Takes the bytes at \p offset (0 for Y, 1 for UV) from each pixel.
 * The auto-vectorizer refuses the strided access (reason 1203), so
 * shuffle explicitly: two 16-byte loads hold 16 pixels, and PSHUFB
 * gathers the wanted bytes into the low half of each.
 */
__declspec(noalias) __declspec(spectre(nomitigation)) void
deinterleave_row(gsl::strict_not_null<const std::byte *__restrict> src_row,
				 gsl::strict_not_null<std::byte *__restrict> dest_row, std::size_t width, std::size_t offset) {
	if (width == 0 or offset > 1)
		throw std::invalid_argument{"Deinterleave row is empty or offset is not 0 or 1"};
	const std::size_t src_bytes{checked_size(2, width)};
	const byte_span src_span{src_row.get(), src_bytes};
	const writable_byte_span dest_span{dest_row.get(), width};
	// The rows may belong to different allocations, so order
	// their addresses with the pointer specialization of
	// std::less, which provides a total order.
	const std::less<const std::byte *> address_less{};
	if (address_less(src_span.data(), std::to_address(dest_span.end())) and
		address_less(dest_span.data(), std::to_address(src_span.end())))
		throw std::invalid_argument{"Deinterleave rows overlap"};

	const __m128i mask{
		_mm_setr_epi8(gsl::narrow<char>(offset + 0), gsl::narrow<char>(offset + 2), gsl::narrow<char>(offset + 4),
					  gsl::narrow<char>(offset + 6), gsl::narrow<char>(offset + 8), gsl::narrow<char>(offset + 10),
					  gsl::narrow<char>(offset + 12), gsl::narrow<char>(offset + 14), -1, -1, -1, -1, -1, -1, -1, -1)};

	std::size_t column{};
	for (; column + 16 <= width; column += 16) {
		[[gsl::suppress("bounds.1",
						justification : "SIMD deinterleave walks the row in 16-pixel steps bounded by the width")]]
			[[gsl::suppress("type.1", justification : "SIMD load reinterprets row bytes as a vector")]] const __m128i
				first{_mm_loadu_si128(reinterpret_cast<const __m128i *>(src_row.get() + 2 * column))};
		[[gsl::suppress("bounds.1",
						justification : "SIMD deinterleave walks the row in 16-pixel steps bounded by the width")]]
			[[gsl::suppress("type.1", justification : "SIMD load reinterprets row bytes as a vector")]] const __m128i
				second{_mm_loadu_si128(reinterpret_cast<const __m128i *>(src_row.get() + 2 * column + 16))};
		const __m128i packed{_mm_unpacklo_epi64(_mm_shuffle_epi8(first, mask), _mm_shuffle_epi8(second, mask))};
		[[gsl::suppress("bounds.1",
						justification : "SIMD deinterleave walks the row in 16-pixel steps bounded by the width")]]
			[[gsl::suppress("type.1",
							justification : "SIMD store reinterprets the destination row as a "
											"vector")]] _mm_storeu_si128(reinterpret_cast<__m128i *>(dest_row.get() +
																									 column),
																		 packed);
	}
	for (; column < width;
		 ++column)[[gsl::suppress("bounds.1", justification : "Scalar tail of the deinterleave, bounded by the width")]]
		dest_row.get()[column] = src_row.get()[2 * column + offset];
}

/**
 * \brief Implementation of copy_frame; see the interface.
 */
void copy_frame(frame_size size, IMFMediaBuffer &buffer, byte_span pixels, pixel_format destination_format) {
	const wil::com_ptr<IMF2DBuffer2> video_2d_buffer{wil::com_query<IMF2DBuffer2>(&buffer)};

	BYTE *scanline{};
	BYTE *buffer_begin{};
	LONG stride{};
	DWORD buffer_size{};

	THROW_IF_FAILED(
		video_2d_buffer->Lock2DSize(MF2DBuffer_LockFlags_Write, &scanline, &stride, &buffer_begin, &buffer_size));
	unique_2d_buffer_unlock_call unlock_guard{video_2d_buffer.get()};

	const std::size_t width{size.width};
	const std::size_t height{size.height};
	if (width == 0 or height == 0 or pixels.size() != checked_size(checked_size(2, width), height) or
		(destination_format == pixel_format::nv12 and (width % 2 != 0 or height % 2 != 0)))
		throw std::invalid_argument{"Frame size does not match the format"};

	// Lock2DSize describes one locked buffer: scanline and
	// buffer_begin point into the same allocation, so the plane
	// extents below are checked as offsets into this span.
	const writable_byte_span buffer_span{to_byte_span(gsl::strict_not_null<BYTE *>{buffer_begin}, buffer_size)};
	const std::ptrdiff_t scanline_offset_signed{std::distance(buffer_begin, scanline)};
	if (scanline_offset_signed < 0)
		throw std::out_of_range{"2D buffer scanline is before the buffer"};
	const std::size_t scanline_offset{gsl::narrow<std::size_t>(scanline_offset_signed)};

	// The NV12 conversion and the packed copy write planes directly,
	// so check every plane extent before handing over.
	// The buffer is allocated from our own YUY2/NV12 media type, so
	// the stride is positive; bottom-up layouts are RGB territory.
	using plane_view = std::mdspan<std::byte, std::dextents<std::size_t, 2>, std::layout_stride>;
	auto checked_plane{[&](std::size_t row_bytes, std::size_t rows, std::size_t dest_row_offset) -> plane_view {
		if (std::cmp_less(stride, row_bytes))
			throw std::invalid_argument{stride <= 0 ? "2D buffer stride is not positive"
													: "2D buffer stride is smaller than a row"};

		const std::size_t stride_bytes{gsl::narrow<std::size_t>(stride)};
		const std::size_t plane_offset{
			checked_add(scanline_offset, checked_size(dest_row_offset, stride_bytes))};
		const std::size_t plane_extent{checked_add(checked_size(rows - 1, stride_bytes), row_bytes)};
		if (plane_offset > buffer_span.size() or plane_extent > buffer_span.size() - plane_offset)
			throw std::out_of_range{"2D buffer is smaller than the frame"};

		return plane_view{buffer_span.subspan(plane_offset, plane_extent).data(),
						  std::layout_stride::mapping{std::dextents<std::size_t, 2>{rows, row_bytes},
													  std::array<std::ptrdiff_t, 2>{stride, 1}}};
	}};

	auto copy_plane{[&](byte_span src, std::size_t row_bytes, std::size_t rows, std::size_t dest_row_offset) -> void {
		if (src.size() != checked_size(row_bytes, rows))
			throw std::invalid_argument{"Plane size does not match its dimensions"};

		const plane_view dest{checked_plane(row_bytes, rows, dest_row_offset)};
		const std::mdspan<const std::byte, std::dextents<std::size_t, 2>> src_view{src.data(), rows, row_bytes};
		for (const std::size_t row : std::views::iota(0uz, rows))
			std::ranges::copy(gsl::span{&src_view[row, 0], row_bytes}, &dest[row, 0]);
	}};

	if (destination_format == pixel_format::nv12) {
		// Convert YUY2 straight into the locked NV12 planes instead of
		// building an intermediate frame and copying it over.
		const std::mdspan<const std::byte, std::dextents<std::size_t, 2>> src{pixels.data(), height,
																				  checked_size(2, width)};

		// Check both planes before writing either, so a bad UV extent
		// cannot leave a half-written Y plane behind.
		const plane_view y_plane{checked_plane(width, height, 0)};
		const plane_view uv_plane{checked_plane(width, height / 2, height)};

		// Y plane: every other byte of the YUY2 frame.
		for (const std::size_t row : std::views::iota(0uz, height))
			deinterleave_row(gsl::make_strict_not_null<const std::byte *__restrict>(&src[row, 0]),
							 gsl::make_strict_not_null<std::byte *__restrict>(&y_plane[row, 0]), width, 0);

		// UV plane: the remaining bytes of the even rows, interleaved
		// U/V, which is exactly the odd bytes in order.
		for (const std::size_t row : std::views::iota(0uz, height / 2))
			deinterleave_row(gsl::make_strict_not_null<const std::byte *__restrict>(&src[2 * row, 0]),
							 gsl::make_strict_not_null<std::byte *__restrict>(&uv_plane[row, 0]), width, 1);
	} else {
		copy_plane(pixels, checked_size(2, width), height, 0);
	}

	// SetCurrentLength needs the contiguous size of the locked
	// layout, which GetContiguousLength reports.
	DWORD contiguous_length{};
	THROW_IF_FAILED(video_2d_buffer->GetContiguousLength(&contiguous_length));

	THROW_IF_FAILED(buffer.SetCurrentLength(contiguous_length));
}

/**
 * \brief Implementation of copy_wave; see the interface.
 */
void copy_wave(IMFMediaBuffer &buffer, byte_span pcm) {
	BYTE *buffer_begin{};
	DWORD buffer_size{};

	// The current length is not needed here, so the third
	// argument is null, as the Lock documentation allows.
	THROW_IF_FAILED(buffer.Lock(&buffer_begin, &buffer_size, nullptr));
	unique_media_buffer_unlock_call unlock_guard{&buffer};

	if (buffer_size < pcm.size())
		throw std::out_of_range{"Audio buffer is smaller than the sample"};

	const gsl::strict_not_null<BYTE *> buffer_begin_not_null{buffer_begin};
	const writable_byte_span dest{to_byte_span(buffer_begin_not_null, buffer_size)};

	std::ranges::copy(pcm, dest.begin());

	THROW_IF_FAILED(buffer.SetCurrentLength(wil::safe_cast<DWORD>(pcm.size())));
}

} // namespace mfoutput::frame_conversion
