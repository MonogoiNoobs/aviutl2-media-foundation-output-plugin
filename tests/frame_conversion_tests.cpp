/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Tests for mfoutput::frame_conversion.
 */

#include <CppUnitTest.h>

#include <mfapi.h>
#include <mfidl.h>

#include <gsl/gsl>

#include <wil/com.h>
#include <winrt/base.h>
#include <wil/resource.h>

#include <ranges>

#pragma comment(lib, "Mfplat")

import mfoutput.frame_conversion;

import std;

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace mfoutput::frame_conversion;

namespace {

/**
 * \brief Scalar reference: the bytes at \p offset of each pixel.
 *
 * Deliberately not the SIMD shuffle the implementation uses, so a
 * shared misunderstanding cannot cancel out.
 */
std::vector<unsigned char> reference_row(const std::vector<unsigned char>& src, std::size_t width, std::size_t offset) {
	std::vector<unsigned char> expected;
	expected.reserve(width);
	for (const std::size_t column : std::views::iota(0uz, width))
		expected.push_back(src.at(2 * column + offset));
	return expected;
}

void check_deinterleave(std::size_t width, std::size_t offset) {
	std::vector<unsigned char> src(2 * width);
	for (const std::size_t index : std::views::iota(0uz, src.size()))
		src.at(index) = static_cast<unsigned char>(index * 7 + 3);

	std::vector<unsigned char> dest(width, 0xEE);
	if (width > 0) {
		deinterleave_row(
			gsl::make_strict_not_null<const unsigned char* __restrict>(src.data()),
			gsl::make_strict_not_null<unsigned char* __restrict>(dest.data()),
			width,
			offset
		);
	}

	Assert::IsTrue(dest == reference_row(src, width, offset),
		std::format(L"width {} offset {}", width, offset).c_str());
}

wil::com_ptr<IMFMediaBuffer> make_memory_buffer(unsigned long size) {
	wil::com_ptr<IMFMediaBuffer> buffer{};
	THROW_IF_FAILED(MFCreateMemoryBuffer(size, std::out_ptr(buffer)));
	return buffer;
}


/**
 * \brief In-memory IMF2DBuffer2 stand-in for copy_frame tests.
 *
 * Plain scalar storage with an explicit stride, deliberately not
 * a real Media Foundation buffer, so the expected bytes below are
 * computed independently of the implementation.
 */
struct fake_2d_buffer : winrt::implements<fake_2d_buffer, IMFMediaBuffer, IMF2DBuffer2> {
	std::vector<BYTE> storage;
	LONG stride{};
	DWORD current_length{};

	fake_2d_buffer(std::size_t size, LONG stride_value)
		: storage(size, 0xEE), stride{ stride_value } {}


	STDMETHODIMP Lock(BYTE** buffer, DWORD* max_length, DWORD* current) override {
		if (buffer == nullptr) return E_POINTER;
		*buffer = storage.data();
		if (max_length != nullptr) *max_length = gsl::narrow<DWORD>(storage.size());
		if (current != nullptr) *current = current_length;
		return S_OK;
	}
	STDMETHODIMP Unlock() override { return S_OK; }
	STDMETHODIMP GetCurrentLength(DWORD* length) override {
		if (length == nullptr) return E_POINTER;
		*length = current_length;
		return S_OK;
	}
	STDMETHODIMP SetCurrentLength(DWORD length) override {
		if (length > storage.size()) return E_INVALIDARG;
		current_length = length;
		return S_OK;
	}
	STDMETHODIMP GetMaxLength(DWORD* length) override {
		if (length == nullptr) return E_POINTER;
		*length = gsl::narrow<DWORD>(storage.size());
		return S_OK;
	}

	STDMETHODIMP Lock2D(BYTE** scanline, LONG* pitch) override {
		if (scanline == nullptr or pitch == nullptr) return E_POINTER;
		*scanline = storage.data();
		*pitch = stride;
		return S_OK;
	}
	STDMETHODIMP Unlock2D() override { return S_OK; }
	STDMETHODIMP GetScanline0AndPitch(BYTE** scanline, LONG* pitch) override {
		return Lock2D(scanline, pitch);
	}
	STDMETHODIMP IsContiguousFormat(BOOL* contiguous) override {
		if (contiguous == nullptr) return E_POINTER;
		*contiguous = FALSE;
		return S_OK;
	}
	STDMETHODIMP GetContiguousLength(DWORD* length) override {
		if (length == nullptr) return E_POINTER;
		*length = gsl::narrow<DWORD>(storage.size());
		return S_OK;
	}
	STDMETHODIMP ContiguousCopyTo(BYTE* dest, DWORD dest_size) override {
		if (dest == nullptr or dest_size < storage.size()) return E_INVALIDARG;
		std::ranges::copy(storage, dest);
		return S_OK;
	}
	STDMETHODIMP ContiguousCopyFrom(const BYTE* src, DWORD src_size) override {
		if (src == nullptr or src_size > storage.size()) return E_INVALIDARG;
		std::ranges::copy_n(src, src_size, storage.begin());
		return S_OK;
	}
	STDMETHODIMP Copy2DTo(IMF2DBuffer2*) override { return E_NOTIMPL; }
	STDMETHODIMP Lock2DSize(MF2DBuffer_LockFlags, BYTE** scanline, LONG* pitch, BYTE** buffer_begin, DWORD* buffer_size) override {
		if (scanline == nullptr or pitch == nullptr or buffer_begin == nullptr or buffer_size == nullptr)
			return E_POINTER;
		*scanline = storage.data();
		*pitch = stride;
		*buffer_begin = storage.data();
		*buffer_size = gsl::narrow<DWORD>(storage.size());
		return S_OK;
	}
};

wil::com_ptr<fake_2d_buffer> make_fake_buffer(std::size_t size, LONG stride) {
	wil::com_ptr<fake_2d_buffer> buffer{};
	buffer.attach(winrt::make_self<fake_2d_buffer>(size, stride).detach());
	return buffer;
}

std::vector<unsigned char> make_yuy2(std::size_t width, std::size_t height) {
	std::vector<unsigned char> pixels(2 * width * height);
	for (const std::size_t index : std::views::iota(0uz, pixels.size()))
		pixels.at(index) = static_cast<unsigned char>(index * 5 + 1);
	return pixels;
}

}

namespace MFOutputTests {

TEST_CLASS(FrameConversionTests) {
public:
	TEST_METHOD(DeinterleaveEvenOffset) {
		for (const std::size_t width : { 1uz, 2uz, 15uz, 16uz, 17uz, 31uz, 32uz, 33uz, 64uz, 100uz })
			check_deinterleave(width, 0);
	}

	TEST_METHOD(DeinterleaveOddOffset) {
		for (const std::size_t width : { 1uz, 2uz, 15uz, 16uz, 17uz, 31uz, 32uz, 33uz, 64uz, 100uz })
			check_deinterleave(width, 1);
	}

	TEST_METHOD(CopyWave) {
		THROW_IF_FAILED(MFStartup(MF_VERSION));
		auto mf_cleanup{ wil::scope_exit([] { MFShutdown(); }) };

		const std::array<unsigned char, 8> pcm{ 1, 2, 3, 4, 5, 6, 7, 8 };
		const wil::com_ptr<IMFMediaBuffer> buffer{ make_memory_buffer(16) };
		copy_wave(*buffer, byte_span{ pcm });

		BYTE* begin{};
		DWORD max_length{};
		DWORD current_length{};
		THROW_IF_FAILED(buffer->Lock(&begin, &max_length, &current_length));
		auto unlock{ wil::scope_exit([&] { buffer->Unlock(); }) };

		Assert::AreEqual(8ul, current_length, L"current length");
		Assert::IsTrue(std::ranges::equal(std::span{ begin, current_length }, pcm), L"bytes copied");
	}

	TEST_METHOD(CopyWaveTooSmallBuffer) {
		THROW_IF_FAILED(MFStartup(MF_VERSION));
		auto mf_cleanup{ wil::scope_exit([] { MFShutdown(); }) };

		const std::array<unsigned char, 8> pcm{ 1, 2, 3, 4, 5, 6, 7, 8 };
		const wil::com_ptr<IMFMediaBuffer> buffer{ make_memory_buffer(4) };
		Assert::ExpectException<std::out_of_range>([&] {
			copy_wave(*buffer, byte_span{ pcm });
		});
	}
	TEST_METHOD(CopyFramePacked) {
		const std::size_t width{ 4 };
		const std::size_t height{ 3 };
		const LONG stride{ 12 };
		const std::vector<unsigned char> pixels{ make_yuy2(width, height) };
		const wil::com_ptr<fake_2d_buffer> buffer{
			make_fake_buffer(gsl::narrow<std::size_t>(stride) * height, stride)
		};
		copy_frame(frame_size{ 4, 3 }, *buffer, byte_span{ pixels }, pixel_format::yuy2);

		for (const std::size_t row : std::views::iota(0uz, height))
			for (const std::size_t column : std::views::iota(0uz, 2 * width))
				Assert::AreEqual(
					static_cast<int>(pixels.at(row * 2 * width + column)),
					static_cast<int>(buffer->storage.at(row * gsl::narrow<std::size_t>(stride) + column)),
					L"packed byte");
		Assert::AreEqual(0xEE, static_cast<int>(buffer->storage.at(2 * width)), L"stride padding untouched");
	}

	TEST_METHOD(CopyFrameNv12) {
		const std::size_t width{ 4 };
		const std::size_t height{ 4 };
		const LONG stride{ 8 };
		const std::vector<unsigned char> pixels{ make_yuy2(width, height) };
		const wil::com_ptr<fake_2d_buffer> buffer{
			make_fake_buffer(gsl::narrow<std::size_t>(stride) * (height + height / 2), stride)
		};
		copy_frame(frame_size{ 4, 4 }, *buffer, byte_span{ pixels }, pixel_format::nv12);

		// Scalar expectation: Y is the even bytes of every row, UV is
		// the odd bytes of the even rows.
		for (const std::size_t row : std::views::iota(0uz, height))
			for (const std::size_t column : std::views::iota(0uz, width))
				Assert::AreEqual(
					static_cast<int>(pixels.at(row * 2 * width + 2 * column)),
					static_cast<int>(buffer->storage.at(row * gsl::narrow<std::size_t>(stride) + column)),
					L"Y byte");
		for (const std::size_t row : std::views::iota(0uz, height / 2))
			for (const std::size_t column : std::views::iota(0uz, width))
				Assert::AreEqual(
					static_cast<int>(pixels.at(2 * row * 2 * width + 2 * column + 1)),
					static_cast<int>(buffer->storage.at((height + row) * gsl::narrow<std::size_t>(stride) + column)),
					L"UV byte");
	}

	TEST_METHOD(CopyFrameSizeMismatch) {
		const std::vector<unsigned char> pixels{ make_yuy2(4, 3) };
		const wil::com_ptr<fake_2d_buffer> buffer{ make_fake_buffer(64, 12) };
		Assert::ExpectException<std::invalid_argument>([&] {
			copy_frame(frame_size{ 4, 2 }, *buffer, byte_span{ pixels }, pixel_format::yuy2);
		});
		Assert::ExpectException<std::invalid_argument>([&] {
			copy_frame(frame_size{ 3, 4 }, *buffer, byte_span{ make_yuy2(3, 4) }, pixel_format::nv12);
		});
	}

	TEST_METHOD(CopyFrameTooSmallBuffer) {
		const std::vector<unsigned char> pixels{ make_yuy2(4, 4) };
		const wil::com_ptr<fake_2d_buffer> buffer{ make_fake_buffer(16, 8) };
		Assert::ExpectException<std::out_of_range>([&] {
			copy_frame(frame_size{ 4, 4 }, *buffer, byte_span{ pixels }, pixel_format::nv12);
		});
		// Nothing was written before the extent check failed.
		Assert::IsTrue(std::ranges::all_of(buffer->storage, [](BYTE value) { return value == 0xEE; }),
			L"buffer untouched");
	}

	TEST_METHOD(CopyFrameStrideTooSmall) {
		const std::vector<unsigned char> pixels{ make_yuy2(4, 3) };
		const wil::com_ptr<fake_2d_buffer> buffer{ make_fake_buffer(64, 4) };
		Assert::ExpectException<std::invalid_argument>([&] {
			copy_frame(frame_size{ 4, 3 }, *buffer, byte_span{ pixels }, pixel_format::yuy2);
		});
	}

	TEST_METHOD(DeinterleaveRejectsBadArguments) {
		std::array<unsigned char, 16> src{};
		std::array<unsigned char, 8> dest{};
		Assert::ExpectException<std::invalid_argument>([&] {
			deinterleave_row(
				gsl::make_strict_not_null<const unsigned char* __restrict>(src.data()),
				gsl::make_strict_not_null<unsigned char* __restrict>(dest.data()), 0, 0);
		});
		Assert::ExpectException<std::invalid_argument>([&] {
			deinterleave_row(
				gsl::make_strict_not_null<const unsigned char* __restrict>(src.data()),
				gsl::make_strict_not_null<unsigned char* __restrict>(dest.data()), 4, 2);
		});
		Assert::ExpectException<std::invalid_argument>([&] {
			deinterleave_row(
				gsl::make_strict_not_null<const unsigned char* __restrict>(src.data()),
				gsl::make_strict_not_null<unsigned char* __restrict>(src.data() + 1), 4, 0);
		});
	}

	TEST_METHOD(CopyFrameZeroSize) {
		const wil::com_ptr<fake_2d_buffer> buffer{ make_fake_buffer(64, 8) };
		Assert::ExpectException<std::invalid_argument>([&] {
			copy_frame(frame_size{ 0, 4 }, *buffer, byte_span{}, pixel_format::yuy2);
		});
		Assert::ExpectException<std::invalid_argument>([&] {
			copy_frame(frame_size{ 4, 0 }, *buffer, byte_span{}, pixel_format::nv12);
		});
	}

};

} // namespace MFOutputTests
