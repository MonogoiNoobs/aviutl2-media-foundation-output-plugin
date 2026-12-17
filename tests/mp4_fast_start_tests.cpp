/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Tests for mfop::mp4_fast_start::relocate_moov_before_mdat.
 */

import mfop:mp4_fast_start;

import std;

using namespace std;
namespace fs = std::filesystem;

namespace {

int failures{ 0 };

void check(bool condition, string_view what) {
	if (not condition) {
		println(cerr, "FAIL: {}", what);
		++failures;
	}
}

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

fs::path write_temp(string_view name, const vector<unsigned char>& data) {
	const fs::path path{ fs::temp_directory_path() / format("mfoutput-test-{}.mp4", name) };
	ofstream output{ path, ios::binary | ios::trunc };
	output.write(reinterpret_cast<const char*>(data.data()), static_cast<streamsize>(data.size()));
	return path;
}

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

void check_no_leftovers(const fs::path& path, string_view what) {
	check(not fs::exists(fs::path{ path }.concat(L".faststart.tmp")), what);
	check(not fs::exists(fs::path{ path }.concat(L".faststart.bak")), what);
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

void test_stco_relocation() {
	const auto moov{ moov_with(chunk_offsets(false, { 100, 200 })) };
	const auto original{ concat({ ftyp(), mdat(64), moov }) };
	const fs::path path{ write_temp("stco", original) };

	check(mfop::mp4_fast_start::relocate_moov_before_mdat(path), "stco: returns true");
	const auto result{ read_all(path) };
	check(result.size() == original.size(), "stco: size preserved");
	check(type_at(result, ftyp().size(), array{ 'm', 'o', 'o', 'v' }), "stco: moov before mdat");
	check(type_at(result, ftyp().size() + moov.size(), array{ 'm', 'd', 'a', 't' }), "stco: mdat after moov");
	check(read_be32_at(result, first_entry_offset()) == 100 + moov.size(), "stco: first entry shifted");
	check(read_be32_at(result, first_entry_offset() + 4) == 200 + moov.size(), "stco: second entry shifted");
	check_no_leftovers(path, "stco: no temp or backup left");
	fs::remove(path);
}

void test_co64_relocation() {
	const auto moov{ moov_with(chunk_offsets(true, { 0x1'0000'0000ULL })) };
	const auto original{ concat({ ftyp(), mdat(32), moov }) };
	const fs::path path{ write_temp("co64", original) };

	check(mfop::mp4_fast_start::relocate_moov_before_mdat(path), "co64: returns true");
	const auto result{ read_all(path) };
	check(read_be64_at(result, first_entry_offset()) == 0x1'0000'0000ULL + moov.size(),
		"co64: entry shifted");
	check_no_leftovers(path, "co64: no temp or backup left");
	fs::remove(path);
}

void test_already_fast_start() {
	const auto original{ concat({ ftyp(), moov_with(chunk_offsets(false, { 100 })), mdat(64) }) };
	const fs::path path{ write_temp("already", original) };

	check(mfop::mp4_fast_start::relocate_moov_before_mdat(path), "already: returns true");
	check(read_all(path) == original, "already: file unchanged");
	fs::remove(path);
}

void test_large_size_moov() {
	const auto inner{ box(array{ 't', 'r', 'a', 'k' },
		box(array{ 'm', 'd', 'i', 'a' },
			box(array{ 'm', 'i', 'n', 'f' },
				box(array{ 's', 't', 'b', 'l' }, chunk_offsets(false, { 100 })))) ) };
	const auto moov{ large_box(array{ 'm', 'o', 'o', 'v' }, inner) };
	const auto original{ concat({ ftyp(), mdat(64), moov }) };
	const fs::path path{ write_temp("largesize", original) };

	check(mfop::mp4_fast_start::relocate_moov_before_mdat(path), "largesize: returns true");
	const auto result{ read_all(path) };
	check(result.size() == original.size(), "largesize: size preserved");
	// The 64-bit header makes the entry sit 8 bytes later than usual.
	check(read_be32_at(result, first_entry_offset() + 8) == 100 + moov.size(),
		"largesize: entry shifted");
	fs::remove(path);
}

void test_open_ended_moov() {
	const auto inner{ box(array{ 't', 'r', 'a', 'k' },
		box(array{ 'm', 'd', 'i', 'a' },
			box(array{ 'm', 'i', 'n', 'f' },
				box(array{ 's', 't', 'b', 'l' }, chunk_offsets(false, { 100 })))) ) };
	const auto moov{ open_box(array{ 'm', 'o', 'o', 'v' }, inner) };
	const auto original{ concat({ ftyp(), mdat(64), moov }) };
	const fs::path path{ write_temp("openended", original) };

	check(mfop::mp4_fast_start::relocate_moov_before_mdat(path), "open-ended: returns true");
	const auto result{ read_all(path) };
	check(result.size() == original.size(), "open-ended: size preserved");
	check(read_be32_at(result, first_entry_offset()) == 100 + moov.size(),
		"open-ended: entry shifted");
	fs::remove(path);
}

void test_missing_boxes() {
	const auto original{ concat({ ftyp(), mdat(64) }) };
	const fs::path path{ write_temp("nomoov", original) };

	check(not mfop::mp4_fast_start::relocate_moov_before_mdat(path), "no moov: returns false");
	check(read_all(path) == original, "no moov: file unchanged");
	fs::remove(path);
}

void test_truncated() {
	auto original{ concat({ ftyp(), mdat(64), moov_with(chunk_offsets(false, { 100 })) }) };
	original.resize(original.size() - 10);
	const fs::path path{ write_temp("truncated", original) };

	check(not mfop::mp4_fast_start::relocate_moov_before_mdat(path), "truncated: returns false");
	check(read_all(path) == original, "truncated: file unchanged");
	check_no_leftovers(path, "truncated: no temp or backup left");
	fs::remove(path);
}

void test_stco_overflow() {
	const auto original{ concat({
		ftyp(), mdat(64),
		moov_with(chunk_offsets(false, { numeric_limits<uint32_t>::max() - 4 }))
	}) };
	const fs::path path{ write_temp("overflow", original) };

	check(not mfop::mp4_fast_start::relocate_moov_before_mdat(path), "overflow: returns false");
	check(read_all(path) == original, "overflow: file unchanged");
	check_no_leftovers(path, "overflow: no temp or backup left");
	fs::remove(path);
}

void test_malformed_entry_count() {
	vector<unsigned char> payload;
	append_be32(payload, 0);
	append_be32(payload, 100); // claims far more entries than fit
	append_be32(payload, 100);
	const auto original{ concat({
		ftyp(), mdat(64),
		moov_with(box(array{ 's', 't', 'c', 'o' }, payload))
	}) };
	const fs::path path{ write_temp("badcount", original) };

	check(not mfop::mp4_fast_start::relocate_moov_before_mdat(path), "bad count: returns false");
	check(read_all(path) == original, "bad count: file unchanged");
	fs::remove(path);
}

} // namespace

int main() {
	test_stco_relocation();
	test_co64_relocation();
	test_already_fast_start();
	test_large_size_moov();
	test_open_ended_moov();
	test_missing_boxes();
	test_truncated();
	test_stco_overflow();
	test_malformed_entry_count();

	if (failures == 0) println("All mp4_fast_start tests passed.");
	return failures == 0 ? 0 : 1;
}
