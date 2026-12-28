/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Tests for mfoutput::mp4_fast_start::relocate_moov_before_mdat.
 */

#include <CppUnitTest.h>

import mfoutput.mp4_fast_start;

import std;

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
namespace fs = std::filesystem;

namespace {

// Scalar big-endian append, deliberately not the bit_cast/byteswap
// the implementation's write_be uses, so an endian misunderstanding
// cannot cancel out between the fixture and the code under test.
template<std::unsigned_integral UInt>
void append_be(std::vector<unsigned char>& out, UInt value) {
	for (std::size_t index{ sizeof(UInt) }; index > 0; --index)
		out.push_back(static_cast<unsigned char>(value >> (8 * (index - 1))));
}

void append_type(std::vector<unsigned char>& out, std::array<char, 4> type) {
	for (const char character : type) out.push_back(static_cast<unsigned char>(character));
}

/**
 * \brief Builds a box with a 32-bit size around \p payload.
 */
std::vector<unsigned char> box(std::array<char, 4> type, const std::vector<unsigned char>& payload) {
	std::vector<unsigned char> out;
	append_be<std::uint32_t>(out, static_cast<std::uint32_t>(payload.size() + 8));
	append_type(out, type);
	out.append_range(payload);
	return out;
}

/**
 * \brief Builds a box with a 64-bit largesize around \p payload.
 */
std::vector<unsigned char> large_box(std::array<char, 4> type, const std::vector<unsigned char>& payload) {
	std::vector<unsigned char> out;
	append_be<std::uint32_t>(out, 1);
	append_type(out, type);
	append_be<std::uint64_t>(out, payload.size() + 16);
	out.append_range(payload);
	return out;
}

/**
 * \brief Builds a size-0 box extending to the end of the file.
 */
std::vector<unsigned char> open_box(std::array<char, 4> type, const std::vector<unsigned char>& payload) {
	std::vector<unsigned char> out;
	append_be<std::uint32_t>(out, 0);
	append_type(out, type);
	out.append_range(payload);
	return out;
}

std::vector<unsigned char> concat(std::initializer_list<std::vector<unsigned char>> parts) {
	std::vector<unsigned char> out;
	for (const auto& part : parts) out.append_range(part);
	return out;
}

/**
 * \brief An stco or co64 box holding \p entries.
 */
std::vector<unsigned char> chunk_offsets(bool wide, std::initializer_list<std::uint64_t> entries) {
	std::vector<unsigned char> payload;
	append_be<std::uint32_t>(payload, 0); // version and flags
	append_be<std::uint32_t>(payload, static_cast<std::uint32_t>(entries.size()));
	for (const std::uint64_t entry : entries) {
		if (wide) append_be<std::uint64_t>(payload, entry);
		else append_be<std::uint32_t>(payload, static_cast<std::uint32_t>(entry));
	}
	return box(wide ? std::array{ 'c', 'o', '6', '4' } : std::array{ 's', 't', 'c', 'o' }, payload);
}

/**
 * \brief Wraps \p inner in the usual moov container nesting.
 */
std::vector<unsigned char> moov_with(const std::vector<unsigned char>& inner) {
	return box(std::array{ 'm', 'o', 'o', 'v' },
		box(std::array{ 't', 'r', 'a', 'k' },
			box(std::array{ 'm', 'd', 'i', 'a' },
				box(std::array{ 'm', 'i', 'n', 'f' },
					box(std::array{ 's', 't', 'b', 'l' }, inner)))));
}

std::vector<unsigned char> ftyp() {
	return box(std::array{ 'f', 't', 'y', 'p' }, { 'i', 's', 'o', 'm', 0, 0, 0, 0 });
}

std::vector<unsigned char> mdat(std::size_t payload_size) {
	return box(std::array{ 'm', 'd', 'a', 't' }, std::vector<unsigned char>(payload_size, 0xAB));
}

/**
 * \brief A temporary MP4 file removed when the test ends, including
 * when an assertion throws.
 */
struct temp_file {
	fs::path path;

	temp_file(std::string_view name, const std::vector<unsigned char>& data)
		: path{ fs::temp_directory_path() / std::format("mfoutput-test-{}.mp4", name) } {
		std::ofstream output{ path, std::ios::binary | std::ios::trunc };
		output.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
	}

	~temp_file() {
		std::error_code error;
		fs::remove(path, error);
	}

	temp_file(const temp_file&) = delete;
	temp_file& operator=(const temp_file&) = delete;
};

std::vector<unsigned char> read_all(const fs::path& path) {
	std::ifstream input{ path, std::ios::binary };
	return { std::istreambuf_iterator<char>{ input }, std::istreambuf_iterator<char>{} };
}

template<std::unsigned_integral UInt>
UInt read_be_at(const std::vector<unsigned char>& data, std::size_t offset) {
	UInt value{};
	for (const std::size_t byte_index : std::views::iota(0uz, sizeof(UInt))) {
		value = static_cast<UInt>((value << 8) | data.at(offset + byte_index));
	}
	return value;
}

bool type_at(const std::vector<unsigned char>& data, std::size_t offset, std::array<char, 4> type) {
	return std::ranges::equal(std::span{ data }.subspan(offset + 4, 4), type,
		[](unsigned char a, char b) { return a == static_cast<unsigned char>(b); });
}

void check_no_leftovers(const fs::path& path) {
	Assert::IsFalse(fs::exists(fs::path{ path }.concat(L".faststart.tmp")),
		L"temporary file left behind");
	Assert::IsFalse(fs::exists(fs::path{ path }.concat(L".faststart.bak")),
		L"backup file left behind");
}

/**
 * \brief Asserts rejection: false, file byte-identical, no leftovers.
 */
void expect_rejected(std::string_view name, const std::vector<unsigned char>& original) {
	const temp_file file{ name, original };
	Assert::IsFalse(mfoutput::mp4_fast_start::relocate_moov_before_mdat(file.path));
	Assert::IsTrue(read_all(file.path) == original, L"file unchanged");
	check_no_leftovers(file.path);
}

/**
 * \brief Offset of the first stco/co64 entry inside a relocated file
 * whose layout is ftyp, moov, mdat.
 */
std::size_t first_entry_offset() {
	// ftyp, then the five nested container headers, then the entry
	// box header, version/flags, and entry count.
	return ftyp().size() + 5 * 8 + 8 + 8;
}

} // namespace

namespace MFOutputTests {

TEST_CLASS(Mp4FastStartTests) {
public:
	TEST_METHOD(StcoRelocation) {
		const auto moov{ moov_with(chunk_offsets(false, { 100, 200 })) };
		const auto original{ concat({ ftyp(), mdat(64), moov }) };
		const temp_file file{ "stco", original };

		Assert::IsTrue(mfoutput::mp4_fast_start::relocate_moov_before_mdat(file.path));
		const auto result{ read_all(file.path) };
		Assert::AreEqual(original.size(), result.size(), L"size preserved");
		Assert::IsTrue(type_at(result, ftyp().size(), std::array{ 'm', 'o', 'o', 'v' }),
			L"moov before mdat");
		Assert::IsTrue(type_at(result, ftyp().size() + moov.size(), std::array{ 'm', 'd', 'a', 't' }),
			L"mdat after moov");
		Assert::AreEqual(static_cast<std::uint32_t>(100 + moov.size()),
			read_be_at<std::uint32_t>(result, first_entry_offset()), L"first entry shifted");
		Assert::AreEqual(static_cast<std::uint32_t>(200 + moov.size()),
			read_be_at<std::uint32_t>(result, first_entry_offset() + sizeof(std::uint32_t)), L"second entry shifted");
		check_no_leftovers(file.path);
	}

	TEST_METHOD(Co64Relocation) {
		const auto moov{ moov_with(chunk_offsets(true, { 0x1'0000'0000ULL })) };
		const auto original{ concat({ ftyp(), mdat(32), moov }) };
		const temp_file file{ "co64", original };

		Assert::IsTrue(mfoutput::mp4_fast_start::relocate_moov_before_mdat(file.path));
		const auto result{ read_all(file.path) };
		Assert::AreEqual(0x1'0000'0000ULL + moov.size(),
			read_be_at<std::uint64_t>(result, first_entry_offset()), L"entry shifted");
		check_no_leftovers(file.path);
	}

	TEST_METHOD(AlreadyFastStart) {
		const auto original{ concat({ ftyp(), moov_with(chunk_offsets(false, { 100 })), mdat(64) }) };
		const temp_file file{ "already", original };

		Assert::IsTrue(mfoutput::mp4_fast_start::relocate_moov_before_mdat(file.path));
		Assert::IsTrue(read_all(file.path) == original, L"file unchanged");
	}

	TEST_METHOD(LargeSizeMoov) {
		const auto inner{ box(std::array{ 't', 'r', 'a', 'k' },
			box(std::array{ 'm', 'd', 'i', 'a' },
				box(std::array{ 'm', 'i', 'n', 'f' },
					box(std::array{ 's', 't', 'b', 'l' }, chunk_offsets(false, { 100 })))) ) };
		const auto moov{ large_box(std::array{ 'm', 'o', 'o', 'v' }, inner) };
		const auto original{ concat({ ftyp(), mdat(64), moov }) };
		const temp_file file{ "largesize", original };

		Assert::IsTrue(mfoutput::mp4_fast_start::relocate_moov_before_mdat(file.path));
		const auto result{ read_all(file.path) };
		Assert::AreEqual(original.size(), result.size(), L"size preserved");
		// The 64-bit header makes the entry sit 8 bytes later than usual.
		Assert::AreEqual(static_cast<std::uint32_t>(100 + moov.size()),
			read_be_at<std::uint32_t>(result, first_entry_offset() + 8), L"entry shifted");
	}

	TEST_METHOD(OpenEndedMoov) {
		const auto inner{ box(std::array{ 't', 'r', 'a', 'k' },
			box(std::array{ 'm', 'd', 'i', 'a' },
				box(std::array{ 'm', 'i', 'n', 'f' },
					box(std::array{ 's', 't', 'b', 'l' }, chunk_offsets(false, { 100 })))) ) };
		const auto moov{ open_box(std::array{ 'm', 'o', 'o', 'v' }, inner) };
		const auto original{ concat({ ftyp(), mdat(64), moov }) };
		const temp_file file{ "openended", original };

		Assert::IsFalse(mfoutput::mp4_fast_start::relocate_moov_before_mdat(file.path));
		Assert::IsTrue(read_all(file.path) == original, L"file unchanged");
		check_no_leftovers(file.path);
	}

	TEST_METHOD(MissingBoxes) {
		const auto original{ concat({ ftyp(), mdat(64) }) };
		const temp_file file{ "nomoov", original };

		Assert::IsFalse(mfoutput::mp4_fast_start::relocate_moov_before_mdat(file.path));
		Assert::IsTrue(read_all(file.path) == original, L"file unchanged");
	}

	TEST_METHOD(Truncated) {
		auto original{ concat({ ftyp(), mdat(64), moov_with(chunk_offsets(false, { 100 })) }) };
		original.resize(original.size() - 10);
		const temp_file file{ "truncated", original };

		Assert::IsFalse(mfoutput::mp4_fast_start::relocate_moov_before_mdat(file.path));
		Assert::IsTrue(read_all(file.path) == original, L"file unchanged");
		check_no_leftovers(file.path);
	}

	TEST_METHOD(StcoOverflow) {
		const auto original{ concat({
			ftyp(), mdat(64),
			moov_with(chunk_offsets(false, { std::numeric_limits<std::uint32_t>::max() - 4 }))
		}) };
		const temp_file file{ "overflow", original };

		Assert::IsFalse(mfoutput::mp4_fast_start::relocate_moov_before_mdat(file.path));
		Assert::IsTrue(read_all(file.path) == original, L"file unchanged");
		check_no_leftovers(file.path);
	}

	TEST_METHOD(MalformedEntryCount) {
		std::vector<unsigned char> payload;
		append_be<std::uint32_t>(payload, 0);
		append_be<std::uint32_t>(payload, 100); // claims far more entries than fit
		append_be<std::uint32_t>(payload, 100);
		const auto original{ concat({
			ftyp(), mdat(64),
			moov_with(box(std::array{ 's', 't', 'c', 'o' }, payload))
		}) };
		const temp_file file{ "badcount", original };

		Assert::IsFalse(mfoutput::mp4_fast_start::relocate_moov_before_mdat(file.path));
		Assert::IsTrue(read_all(file.path) == original, L"file unchanged");
	}

	TEST_METHOD(EmptyFile) {
		expect_rejected("empty", {});
	}

	TEST_METHOD(DuplicateMoov) {
		const auto moov{ moov_with(chunk_offsets(false, { 100 })) };
		expect_rejected("dupmoov", concat({ ftyp(), mdat(16), moov, moov }));
	}

	TEST_METHOD(TrailingData) {
		auto original{ concat({ ftyp(), mdat(16), moov_with(chunk_offsets(false, { 100 })) }) };
		original.push_back(0x00);
		expect_rejected("trailing", original);
	}

	TEST_METHOD(BoxBeyondEndOfFile) {
		std::vector<unsigned char> huge;
		append_be<std::uint32_t>(huge, 0xFFFF'FFFFu);
		append_type(huge, std::array{ 'm', 'd', 'a', 't' });
		expect_rejected("hugebox",
			concat({ ftyp(), huge, moov_with(chunk_offsets(false, { 100 })) }));
	}

	TEST_METHOD(Co64Overflow) {
		expect_rejected("co64overflow", concat({
			ftyp(), mdat(16),
			moov_with(chunk_offsets(true, { std::numeric_limits<std::uint64_t>::max() - 4 }))
		}));
	}

	TEST_METHOD(DeeplyNestedMoov) {
		std::vector<unsigned char> inner{ chunk_offsets(false, { 100 }) };
		for (int level{ 0 }; level < 64; ++level)
			inner = box(std::array{ 't', 'r', 'a', 'k' }, inner);
		expect_rejected("deepnest",
			concat({ ftyp(), mdat(16), box(std::array{ 'm', 'o', 'o', 'v' }, inner) }));
	}

	TEST_METHOD(ExistingTempFile) {
		const auto original{ concat({ ftyp(), mdat(16), moov_with(chunk_offsets(false, { 100 })) }) };
		const temp_file file{ "existingtemp", original };
		const fs::path temp_path{ fs::path{ file.path }.concat(L".faststart.tmp") };
		{ std::ofstream blocker{ temp_path, std::ios::binary }; blocker << "keep"; }
		Assert::IsFalse(mfoutput::mp4_fast_start::relocate_moov_before_mdat(file.path));
		Assert::IsTrue(read_all(file.path) == original, L"file unchanged");
		Assert::IsTrue(fs::exists(temp_path), L"pre-existing temp untouched");
		std::error_code error;
		fs::remove(temp_path, error);
	}
};

} // namespace MFOutputTests
