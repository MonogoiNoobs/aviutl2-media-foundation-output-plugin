/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Tests for mfop::mp4_fast_start::relocate_moov_before_mdat.
 */

#include <CppUnitTest.h>

import mfop.mp4_fast_start;

import std;

using namespace std;
using namespace Microsoft::VisualStudio::CppUnitTestFramework;
namespace fs = std::filesystem;

namespace {

void append_be32(vector<unsigned char>& out, uint32_t value) {
	out.push_back(static_cast<unsigned char>(value >> 24));
	out.push_back(static_cast<unsigned char>(value >> 16));
	out.push_back(static_cast<unsigned char>(value >> 8));
	out.push_back(static_cast<unsigned char>(value));
}

void append_be64(vector<unsigned char>& out, uint64_t value) {
	append_be32(out, static_cast<uint32_t>(value >> 32));
	append_be32(out, static_cast<uint32_t>(value));
}

void append_type(vector<unsigned char>& out, array<char, 4> type) {
	for (const char c : type) out.push_back(static_cast<unsigned char>(c));
}

/**
 * \brief Builds a box with a 32-bit size around \p payload.
 */
vector<unsigned char> box(array<char, 4> type, const vector<unsigned char>& payload) {
	vector<unsigned char> out;
	append_be32(out, static_cast<uint32_t>(payload.size() + 8));
	append_type(out, type);
	out.insert(out.end(), payload.begin(), payload.end());
	return out;
}

/**
 * \brief Builds a box with a 64-bit largesize around \p payload.
 */
vector<unsigned char> large_box(array<char, 4> type, const vector<unsigned char>& payload) {
	vector<unsigned char> out;
	append_be32(out, 1);
	append_type(out, type);
	append_be64(out, payload.size() + 16);
	out.insert(out.end(), payload.begin(), payload.end());
	return out;
}

/**
 * \brief Builds a size-0 box extending to the end of the file.
 */
vector<unsigned char> open_box(array<char, 4> type, const vector<unsigned char>& payload) {
	vector<unsigned char> out;
	append_be32(out, 0);
	append_type(out, type);
	out.insert(out.end(), payload.begin(), payload.end());
	return out;
}

vector<unsigned char> concat(initializer_list<vector<unsigned char>> parts) {
	vector<unsigned char> out;
	for (const auto& part : parts) out.insert(out.end(), part.begin(), part.end());
	return out;
}

/**
 * \brief An stco or co64 box holding \p entries.
 */
vector<unsigned char> chunk_offsets(bool wide, initializer_list<uint64_t> entries) {
	vector<unsigned char> payload;
	append_be32(payload, 0); // version and flags
	append_be32(payload, static_cast<uint32_t>(entries.size()));
	for (const uint64_t entry : entries) {
		if (wide) append_be64(payload, entry);
		else append_be32(payload, static_cast<uint32_t>(entry));
	}
	return box(wide ? array{ 'c', 'o', '6', '4' } : array{ 's', 't', 'c', 'o' }, payload);
}

/**
 * \brief Wraps \p inner in the usual moov container nesting.
 */
vector<unsigned char> moov_with(const vector<unsigned char>& inner) {
	return box(array{ 'm', 'o', 'o', 'v' },
		box(array{ 't', 'r', 'a', 'k' },
			box(array{ 'm', 'd', 'i', 'a' },
				box(array{ 'm', 'i', 'n', 'f' },
					box(array{ 's', 't', 'b', 'l' }, inner)))));
}

vector<unsigned char> ftyp() {
	return box(array{ 'f', 't', 'y', 'p' }, { 'i', 's', 'o', 'm', 0, 0, 0, 0 });
}

vector<unsigned char> mdat(size_t payload_size) {
	return box(array{ 'm', 'd', 'a', 't' }, vector<unsigned char>(payload_size, 0xAB));
}

/**
 * \brief A temporary MP4 file removed when the test ends, including
 * when an assertion throws.
 */
struct temp_file {
	fs::path path;

	temp_file(string_view name, const vector<unsigned char>& data)
		: path{ fs::temp_directory_path() / format("mfoutput-test-{}.mp4", name) } {
		ofstream output{ path, ios::binary | ios::trunc };
		output.write(reinterpret_cast<const char*>(data.data()), static_cast<streamsize>(data.size()));
	}

	~temp_file() {
		error_code ec;
		fs::remove(path, ec);
	}

	temp_file(const temp_file&) = delete;
	temp_file& operator=(const temp_file&) = delete;
};

vector<unsigned char> read_all(const fs::path& path) {
	ifstream input{ path, ios::binary };
	return { istreambuf_iterator<char>{ input }, istreambuf_iterator<char>{} };
}

uint32_t read_be32_at(const vector<unsigned char>& data, size_t offset) {
	return (static_cast<uint32_t>(data.at(offset)) << 24)
		| (static_cast<uint32_t>(data.at(offset + 1)) << 16)
		| (static_cast<uint32_t>(data.at(offset + 2)) << 8)
		| static_cast<uint32_t>(data.at(offset + 3));
}

uint64_t read_be64_at(const vector<unsigned char>& data, size_t offset) {
	return (static_cast<uint64_t>(read_be32_at(data, offset)) << 32)
		| read_be32_at(data, offset + 4);
}

bool type_at(const vector<unsigned char>& data, size_t offset, array<char, 4> type) {
	return ranges::equal(span{ data }.subspan(offset + 4, 4), type,
		[](unsigned char a, char b) { return a == static_cast<unsigned char>(b); });
}

void check_no_leftovers(const fs::path& path) {
	Assert::IsFalse(fs::exists(fs::path{ path }.concat(L".faststart.tmp")),
		L"temporary file left behind");
	Assert::IsFalse(fs::exists(fs::path{ path }.concat(L".faststart.bak")),
		L"backup file left behind");
}

/**
 * \brief Offset of the first stco/co64 entry inside a relocated file
 * whose layout is ftyp, moov, mdat.
 */
size_t first_entry_offset() {
	// ftyp, then the five nested container headers, then the entry
	// box header, version/flags, and entry count.
	return ftyp().size() + 5 * 8 + 8 + 8;
}

} // namespace

namespace mfop_tests {

TEST_CLASS(Mp4FastStartTests) {
public:
	TEST_METHOD(StcoRelocation) {
		const auto moov{ moov_with(chunk_offsets(false, { 100, 200 })) };
		const auto original{ concat({ ftyp(), mdat(64), moov }) };
		const temp_file file{ "stco", original };

		Assert::IsTrue(mfop::mp4_fast_start::relocate_moov_before_mdat(file.path));
		const auto result{ read_all(file.path) };
		Assert::AreEqual(original.size(), result.size(), L"size preserved");
		Assert::IsTrue(type_at(result, ftyp().size(), array{ 'm', 'o', 'o', 'v' }),
			L"moov before mdat");
		Assert::IsTrue(type_at(result, ftyp().size() + moov.size(), array{ 'm', 'd', 'a', 't' }),
			L"mdat after moov");
		Assert::AreEqual(static_cast<uint32_t>(100 + moov.size()),
			read_be32_at(result, first_entry_offset()), L"first entry shifted");
		Assert::AreEqual(static_cast<uint32_t>(200 + moov.size()),
			read_be32_at(result, first_entry_offset() + 4), L"second entry shifted");
		check_no_leftovers(file.path);
	}

	TEST_METHOD(Co64Relocation) {
		const auto moov{ moov_with(chunk_offsets(true, { 0x1'0000'0000ULL })) };
		const auto original{ concat({ ftyp(), mdat(32), moov }) };
		const temp_file file{ "co64", original };

		Assert::IsTrue(mfop::mp4_fast_start::relocate_moov_before_mdat(file.path));
		const auto result{ read_all(file.path) };
		Assert::AreEqual(0x1'0000'0000ULL + moov.size(),
			read_be64_at(result, first_entry_offset()), L"entry shifted");
		check_no_leftovers(file.path);
	}

	TEST_METHOD(AlreadyFastStart) {
		const auto original{ concat({ ftyp(), moov_with(chunk_offsets(false, { 100 })), mdat(64) }) };
		const temp_file file{ "already", original };

		Assert::IsTrue(mfop::mp4_fast_start::relocate_moov_before_mdat(file.path));
		Assert::IsTrue(read_all(file.path) == original, L"file unchanged");
	}

	TEST_METHOD(LargeSizeMoov) {
		const auto inner{ box(array{ 't', 'r', 'a', 'k' },
			box(array{ 'm', 'd', 'i', 'a' },
				box(array{ 'm', 'i', 'n', 'f' },
					box(array{ 's', 't', 'b', 'l' }, chunk_offsets(false, { 100 })))) ) };
		const auto moov{ large_box(array{ 'm', 'o', 'o', 'v' }, inner) };
		const auto original{ concat({ ftyp(), mdat(64), moov }) };
		const temp_file file{ "largesize", original };

		Assert::IsTrue(mfop::mp4_fast_start::relocate_moov_before_mdat(file.path));
		const auto result{ read_all(file.path) };
		Assert::AreEqual(original.size(), result.size(), L"size preserved");
		// The 64-bit header makes the entry sit 8 bytes later than usual.
		Assert::AreEqual(static_cast<uint32_t>(100 + moov.size()),
			read_be32_at(result, first_entry_offset() + 8), L"entry shifted");
	}

	TEST_METHOD(OpenEndedMoov) {
		const auto inner{ box(array{ 't', 'r', 'a', 'k' },
			box(array{ 'm', 'd', 'i', 'a' },
				box(array{ 'm', 'i', 'n', 'f' },
					box(array{ 's', 't', 'b', 'l' }, chunk_offsets(false, { 100 })))) ) };
		const auto moov{ open_box(array{ 'm', 'o', 'o', 'v' }, inner) };
		const auto original{ concat({ ftyp(), mdat(64), moov }) };
		const temp_file file{ "openended", original };

		Assert::IsTrue(mfop::mp4_fast_start::relocate_moov_before_mdat(file.path));
		const auto result{ read_all(file.path) };
		Assert::AreEqual(original.size(), result.size(), L"size preserved");
		Assert::AreEqual(static_cast<uint32_t>(100 + moov.size()),
			read_be32_at(result, first_entry_offset()), L"entry shifted");
	}

	TEST_METHOD(MissingBoxes) {
		const auto original{ concat({ ftyp(), mdat(64) }) };
		const temp_file file{ "nomoov", original };

		Assert::IsFalse(mfop::mp4_fast_start::relocate_moov_before_mdat(file.path));
		Assert::IsTrue(read_all(file.path) == original, L"file unchanged");
	}

	TEST_METHOD(Truncated) {
		auto original{ concat({ ftyp(), mdat(64), moov_with(chunk_offsets(false, { 100 })) }) };
		original.resize(original.size() - 10);
		const temp_file file{ "truncated", original };

		Assert::IsFalse(mfop::mp4_fast_start::relocate_moov_before_mdat(file.path));
		Assert::IsTrue(read_all(file.path) == original, L"file unchanged");
		check_no_leftovers(file.path);
	}

	TEST_METHOD(StcoOverflow) {
		const auto original{ concat({
			ftyp(), mdat(64),
			moov_with(chunk_offsets(false, { numeric_limits<uint32_t>::max() - 4 }))
		}) };
		const temp_file file{ "overflow", original };

		Assert::IsFalse(mfop::mp4_fast_start::relocate_moov_before_mdat(file.path));
		Assert::IsTrue(read_all(file.path) == original, L"file unchanged");
		check_no_leftovers(file.path);
	}

	TEST_METHOD(MalformedEntryCount) {
		vector<unsigned char> payload;
		append_be32(payload, 0);
		append_be32(payload, 100); // claims far more entries than fit
		append_be32(payload, 100);
		const auto original{ concat({
			ftyp(), mdat(64),
			moov_with(box(array{ 's', 't', 'c', 'o' }, payload))
		}) };
		const temp_file file{ "badcount", original };

		Assert::IsFalse(mfop::mp4_fast_start::relocate_moov_before_mdat(file.path));
		Assert::IsTrue(read_all(file.path) == original, L"file unchanged");
	}
};

} // namespace mfop_tests
