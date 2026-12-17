/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Implementation of the mfop.mp4_fast_start module.
 */

module;

#include <gsl/narrow>
#include <gsl/span>

#include <ranges>

module mfop.mp4_fast_start;

import std;

using namespace std;

namespace mfop::mp4_fast_start {

namespace {

/**
 * \brief Fast start by post-processing: move the moov box before mdat
 * and shift the chunk offsets (stco/co64) by the size of moov.
 *
 * The sink writer cannot do this itself:
 * MF_MPEG4SINK_MOOV_BEFORE_MDAT fails in Finalize with
 * E_ACCESSDENIED, and MFTranscodeContainerType_FMPEG4 produces
 * fragmented MP4 instead of a regular fast-start MP4.
 */


/**
 * \brief One top-level MP4 box: file offset, total size, and type.
 */
struct mp4_box {
	uint64_t offset{};
	uint64_t size{};
	array<char, 4> type{};
};

/**
 * \brief Reads a big-endian 32-bit integer.
 */
constexpr uint32_t read_be32(gsl::span<const unsigned char, 4> p) {
	const uint32_t value{ bit_cast<uint32_t>(array{ gsl::at(p, 0), gsl::at(p, 1), gsl::at(p, 2), gsl::at(p, 3) }) };
	if constexpr (endian::native == endian::big) {
		return value;
	} else {
		return byteswap(value);
	}
}

/**
 * \brief Reads a big-endian 64-bit integer.
 */
constexpr uint64_t read_be64(gsl::span<const unsigned char, 8> p) {
	const uint64_t value{ bit_cast<uint64_t>(array{ gsl::at(p, 0), gsl::at(p, 1), gsl::at(p, 2), gsl::at(p, 3), gsl::at(p, 4), gsl::at(p, 5), gsl::at(p, 6), gsl::at(p, 7) }) };
	if constexpr (endian::native == endian::big) {
		return value;
	} else {
		return byteswap(value);
	}
}

/**
 * \brief Writes a big-endian 32-bit integer.
 */
constexpr void write_be32(gsl::span<unsigned char, 4> p, uint32_t value) {
	const uint32_t swapped{ endian::native == endian::big ? value : byteswap(value) };
	const array<unsigned char, 4> bytes{ bit_cast<array<unsigned char, 4>>(swapped) };
	ranges::copy(bytes, p.begin());
}

/**
 * \brief Writes a big-endian 64-bit integer.
 */
constexpr void write_be64(gsl::span<unsigned char, 8> p, uint64_t value) {
	const uint64_t swapped{ endian::native == endian::big ? value : byteswap(value) };
	const array<unsigned char, 8> bytes{ bit_cast<array<unsigned char, 8>>(swapped) };
	ranges::copy(bytes, p.begin());
}

/**
 * \brief Lists the top-level boxes of the file.
 *
 * Handles 64-bit sizes and the size-0 form extending to the end
 * of the file. Stops at the first truncated or malformed box,
 * returning the boxes read so far.
 */
vector<mp4_box> read_top_level_boxes(ifstream& input, uint64_t file_size) {
	vector<mp4_box> boxes;
	uint64_t offset{ 0 };
	while (offset + 8 <= file_size) {
		array<unsigned char, 16> header{};
		input.seekg(gsl::narrow<streamoff>(offset));
		[[gsl::suppress("type.1", justification: "istream reads into a char buffer; the header bytes are parsed as unsigned char")]]
		input.read(reinterpret_cast<char*>(header.data()), 8);
		if (not input) break;

		uint64_t size{ read_be32(gsl::span{ header }.first<4>()) };
		size_t header_size{ 8uz };
		if (size == 1) {
			[[gsl::suppress("type.1", justification: "istream reads into a char buffer; the header bytes are parsed as unsigned char")]]
			input.read(reinterpret_cast<char*>(gsl::span{ header }.subspan<8, 8>().data()), 8);
			if (not input) break;
			size = read_be64(gsl::span{ header }.subspan<8, 8>());
			header_size = 16;
		} else if (size == 0) {
			size = file_size - offset;
		}
		if (size < header_size or offset + size > file_size) break;

		mp4_box box{ offset, size, {} };
		ranges::copy_n(header.begin() + 4, 4, box.type.begin());
		boxes.push_back(box);
		offset += size;
	}
	return boxes;
}

/**
 * \brief Adds \p delta to every stco/co64 entry in the in-memory moov.
 *
 * Recurses into the container boxes. On false the box may be
 * partly modified; the caller discards it.
 * \return False on a malformed box or a 32-bit offset overflow.
 */
bool adjust_chunk_offsets(gsl::span<unsigned char> box, uint64_t delta) {
	static constexpr array container_types{
		array{ 'm', 'o', 'o', 'v' },
		array{ 't', 'r', 'a', 'k' },
		array{ 'm', 'd', 'i', 'a' },
		array{ 'm', 'i', 'n', 'f' },
		array{ 's', 't', 'b', 'l' }
	};

	size_t offset{ 0 };
	while (offset + 8 <= box.size()) {
		const uint32_t size32{ read_be32(box.subspan(offset).first<4>()) };
		uint64_t size{ size32 };
		size_t header_size{ 8uz };
		if (size32 == 1) {
			if (offset + 16 > box.size()) return false;
			size = read_be64(box.subspan(offset + 8).first<8>());
			header_size = 16;
		} else if (size32 == 0) {
			size = box.size() - offset;
		}
		if (size < header_size or offset + size > box.size()) return false;

		array<char, 4> type{};
		ranges::copy_n(box.begin() + offset + 4, 4, type.begin());
		const gsl::span<unsigned char> payload{ box.subspan(offset + header_size, gsl::narrow<size_t>(size) - header_size) };

		if (ranges::contains(container_types, type)) {
			if (not adjust_chunk_offsets(payload, delta)) return false;
		} else if (type == array{ 's', 't', 'c', 'o' } or type == array{ 'c', 'o', '6', '4' }) {
			const size_t entry_size{ gsl::at(type, 0) == 's' ? 4uz : 8uz };
			if (payload.size() < 8) return false;
			const uint32_t entry_count{ read_be32(payload.subspan(4).first<4>()) };
			if (payload.size() < 8 + entry_count * entry_size) return false;
			for (const uint32_t i : views::iota(0u, entry_count)) {
				const gsl::span<unsigned char> entry{ payload.subspan(8 + i * entry_size, entry_size) };
				if (entry_size == 4) {
					const uint64_t value{ static_cast<uint64_t>(read_be32(entry.first<4>())) + delta };
					if (value > numeric_limits<uint32_t>::max()) return false;
					write_be32(entry.first<4>(), gsl::narrow<uint32_t>(value));
				} else {
					write_be64(entry.first<8>(), read_be64(entry.first<8>()) + delta);
				}
			}
		}
		offset += gsl::narrow<size_t>(size);
	}
	return offset == box.size();
}

/**
 * \brief Copies the byte range [\p begin, \p end) between streams.
 * \return False on a short read or a failed write.
 */
bool copy_range(ifstream& input, ofstream& output, uint64_t begin, uint64_t end) {
	vector<char> buffer(1024 * 1024);
	input.seekg(gsl::narrow<streamoff>(begin));
	uint64_t remaining{ end - begin };
	while (remaining > 0) {
		const uint64_t chunk{ remaining < buffer.size() ? remaining : static_cast<uint64_t>(buffer.size()) };
		input.read(buffer.data(), gsl::narrow<streamsize>(chunk));
		if (input.gcount() != gsl::narrow<streamsize>(chunk)) return false;
		output.write(buffer.data(), gsl::narrow<streamsize>(chunk));
		if (not output) return false;
		remaining -= chunk;
	}
	return true;
}

}

/**
 * \brief Implementation of mp4_fast_start::relocate_moov_before_mdat;
 * see the mfop.mp4_fast_start interface.
 */
bool relocate_moov_before_mdat(const filesystem::path& path) {
	ifstream input{ path, ios::binary };
	if (not input) return false;

	const uint64_t file_size{ filesystem::file_size(path) };
	const vector<mp4_box> boxes{ read_top_level_boxes(input, file_size) };

	const auto find_box{ [&](array<char, 4> type) -> optional<mp4_box> {
		const vector<mp4_box>::const_iterator it{ ranges::find(boxes, type, &mp4_box::type) };
		return it == boxes.end() ? nullopt : optional{ *it };
	} };
	const optional<mp4_box> moov{ find_box(array{ 'm', 'o', 'o', 'v' }) };
	const optional<mp4_box> mdat{ find_box(array{ 'm', 'd', 'a', 't' }) };
	if (not moov.has_value() or not mdat.has_value()) return false;
	if (moov->offset < mdat->offset) return true;

	// Read moov and shift its chunk offsets by its own size: everything
	// from mdat onwards moves that far when moov is inserted before it.
	vector<unsigned char> moov_data(gsl::narrow<size_t>(moov->size));
	input.seekg(gsl::narrow<streamoff>(moov->offset));
	[[gsl::suppress("type.1", justification: "istream reads into a char buffer; moov bytes are parsed as unsigned char")]]
	input.read(reinterpret_cast<char*>(moov_data.data()), gsl::narrow<streamsize>(moov_data.size()));
	if (not input) return false;
	if (not adjust_chunk_offsets(moov_data, moov->size)) return false;

	filesystem::path temp_path{ path };
	temp_path += L".faststart.tmp";
	{
		ofstream output{ temp_path, ios::binary | ios::trunc };
		if (not output) return false;
		const bool ok{
			copy_range(input, output, 0, mdat->offset)
			and [&] {
				[[gsl::suppress("type.1", justification: "ostream writes from a char buffer; moov bytes are held as unsigned char")]]
				output.write(reinterpret_cast<const char*>(moov_data.data()), gsl::narrow<streamsize>(moov_data.size()));
				return static_cast<bool>(output);
			}()
			and copy_range(input, output, mdat->offset, moov->offset)
			and copy_range(input, output, moov->offset + moov->size, file_size)
		};
		output.close();
		if (not ok or filesystem::file_size(temp_path) != file_size) {
			filesystem::remove(temp_path);
			return false;
		}
	}
	input.close();

	// Replace the original, keeping a backup until the swap succeeds.
	filesystem::path backup_path{ path };
	backup_path += L".faststart.bak";
	filesystem::remove(backup_path);
	error_code ec;
	filesystem::rename(path, backup_path, ec);
	if (ec) {
		filesystem::remove(temp_path);
		return false;
	}
	filesystem::rename(temp_path, path, ec);
	if (ec) {
		filesystem::rename(backup_path, path, ec);
		filesystem::remove(temp_path);
		return false;
	}
	filesystem::remove(backup_path);
	return true;
}

}
