/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Tests for mfoutput::frame_conversion.
 */

#include <CppUnitTest.h>

#define NOMINMAX
#include <mfapi.h>
#include <mfidl.h>

#include <gsl/gsl>

#include <wil/com.h>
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
};

} // namespace MFOutputTests
