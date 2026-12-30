/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Implementation of the mfoutput.mp4_fast_start module.
 */

module;

#include <gsl/narrow>
#include <gsl/span>
#include <gsl/util>

#include <ranges>

module mfoutput.mp4_fast_start;

import std;

namespace mfoutput::mp4_fast_start {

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
	std::uint64_t offset{};
	std::uint64_t size{};
	std::array<char, 4> type{};
	bool extends_to_end{};
};

/**
 * \brief Reads a big-endian unsigned integer.
 */
template <std::unsigned_integral UInt>
constexpr UInt read_be(gsl::span<const unsigned char, sizeof(UInt)> bytes_span) noexcept {
	std::array<unsigned char, sizeof(UInt)> bytes{};
	std::ranges::copy(bytes_span, bytes.begin());
	const UInt value{std::bit_cast<UInt>(bytes)};
	if constexpr (std::endian::native == std::endian::big) {
		return value;
	} else {
		return std::byteswap(value);
	}
}

/**
 * \brief Writes a big-endian unsigned integer.
 */
template <std::unsigned_integral UInt>
constexpr void write_be(gsl::span<unsigned char, sizeof(UInt)> bytes_span, UInt value) noexcept {
	const UInt swapped{std::endian::native == std::endian::big ? value : std::byteswap(value)};
	const std::array<unsigned char, sizeof(UInt)> bytes{
		std::bit_cast<std::array<unsigned char, sizeof(UInt)>>(swapped)};
	std::ranges::copy(bytes, bytes_span.begin());
}

/**
 * \brief Lists the top-level boxes of the file.
 *
 * Handles 64-bit sizes and the size-0 form extending to the end
 * of the file. Stops at the first truncated or malformed box,
 * returning the boxes read so far.
 */
std::vector<mp4_box> read_top_level_boxes(std::ifstream &input, std::uint64_t file_size) {
	std::vector<mp4_box> boxes;
	std::uint64_t offset{0};
	while (file_size - offset >= 8) {
		std::array<unsigned char, 16> header{};
		input.seekg(gsl::narrow<std::streamoff>(offset));
		[[gsl::suppress(
			"type.1",
			justification : "istream reads into a char buffer; the header bytes are parsed as unsigned char")]] input
			.read(reinterpret_cast<char *>(header.data()), 8);
		if (input.fail())
			break;

		std::uint64_t size{read_be<std::uint32_t>(gsl::span{header}.first<sizeof(std::uint32_t)>())};
		std::size_t header_size{8uz};
		if (size == 1) {
			[[gsl::suppress("type.1", justification : "istream reads into a char buffer; the header bytes are parsed "
													  "as unsigned char")]] input
				.read(reinterpret_cast<char *>(gsl::span{header}.subspan<8, sizeof(std::uint64_t)>().data()), 8);
			if (input.fail())
				break;
			size = read_be<std::uint64_t>(gsl::span{header}.subspan<8, sizeof(std::uint64_t)>());
			header_size = 16;
		}
		const bool extends_to_end{size == 0};
		if (extends_to_end) {
			size = file_size - offset;
		}
		if (size < header_size or size > file_size - offset)
			break;

		mp4_box box{offset, size, {}, extends_to_end};
		std::ranges::copy_n(header.begin() + 4, 4, box.type.begin());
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
bool adjust_chunk_offsets(gsl::span<unsigned char> box, std::uint64_t delta, std::uint64_t file_size,
						  std::size_t depth = 0) {
	// Legitimate nesting is moov/trak/mdia/minf/stbl; cap recursion
	// so a crafted file cannot exhaust the stack.
	if (depth > 32)
		return false;
	static constexpr std::array container_types{std::array{'m', 'o', 'o', 'v'}, std::array{'t', 'r', 'a', 'k'},
												std::array{'m', 'd', 'i', 'a'}, std::array{'m', 'i', 'n', 'f'},
												std::array{'s', 't', 'b', 'l'}};

	std::size_t offset{0};
	while (box.size() - offset >= 8) {
		const std::uint32_t size32{read_be<std::uint32_t>(box.subspan(offset).first<sizeof(std::uint32_t)>())};
		std::uint64_t size{size32};
		std::size_t header_size{8uz};
		if (size32 == 1) {
			if (box.size() - offset < 16)
				return false;
			size = read_be<std::uint64_t>(box.subspan(offset + 8).first<sizeof(std::uint64_t)>());
			header_size = 16;
		} else if (size32 == 0) {
			size = box.size() - offset;
		}
		if (size < header_size or size > box.size() - offset)
			return false;

		std::array<char, 4> type{};
		std::ranges::copy_n(box.begin() + offset + 4, 4, type.begin());
		const gsl::span<unsigned char> payload{
			box.subspan(offset + header_size, gsl::narrow<std::size_t>(size) - header_size)};

		if (std::ranges::contains(container_types, type)) {
			if (not adjust_chunk_offsets(payload, delta, file_size, depth + 1))
				return false;
		} else if (type == std::array{'s', 't', 'c', 'o'} or type == std::array{'c', 'o', '6', '4'}) {
			const std::size_t entry_size{gsl::at(type, 0) == 's' ? sizeof(std::uint32_t) : sizeof(std::uint64_t)};
			if (payload.size() < 8)
				return false;
			const std::uint32_t entry_count{read_be<std::uint32_t>(payload.subspan(4).first<sizeof(std::uint32_t)>())};
			if (entry_count > (payload.size() - 8) / entry_size)
				return false;
			for (const std::uint32_t entry_index : std::views::iota(0u, entry_count)) {
				const gsl::span<unsigned char> entry{payload.subspan(8 + entry_index * entry_size, entry_size)};
				const std::uint64_t original{entry_size == sizeof(std::uint32_t)
												 ? read_be<std::uint32_t>(entry.first<sizeof(std::uint32_t)>())
												 : read_be<std::uint64_t>(entry.first<sizeof(std::uint64_t)>())};
				if (delta > std::numeric_limits<std::uint64_t>::max() - original)
					return false;
				const std::uint64_t value{original + delta};
				if (entry_size == sizeof(std::uint32_t)) {
					if (value > std::numeric_limits<std::uint32_t>::max())
						return false;
					write_be<std::uint32_t>(entry.first<sizeof(std::uint32_t)>(), gsl::narrow<std::uint32_t>(value));
				} else {
					write_be<std::uint64_t>(entry.first<sizeof(std::uint64_t)>(), value);
				}
			}
		}
		offset += gsl::narrow<std::size_t>(size);
	}
	return offset == box.size();
}

/**
 * \brief Copies the byte range [\p begin, \p end) between streams.
 * \return False on a short read or a failed write.
 * \throws std::out_of_range when \p begin is past \p end.
 */
bool copy_range(std::ifstream &input, std::ofstream &output, std::uint64_t begin, std::uint64_t end) {
	if (begin > end)
		throw std::out_of_range{"copy_range: begin is past end"};
	std::vector<char> buffer(1024 * 1024);
	input.seekg(gsl::narrow<std::streamoff>(begin));
	std::uint64_t remaining{end - begin};
	while (remaining > 0) {
		const std::uint64_t chunk{remaining < buffer.size() ? remaining : static_cast<std::uint64_t>(buffer.size())};
		input.read(buffer.data(), gsl::narrow<std::streamsize>(chunk));
		if (input.gcount() != gsl::narrow<std::streamsize>(chunk))
			return false;
		output.write(buffer.data(), gsl::narrow<std::streamsize>(chunk));
		if (output.fail())
			return false;
		remaining -= chunk;
	}
	return true;
}

} // namespace

/**
 * \brief Implementation of mp4_fast_start::relocate_moov_before_mdat;
 * see the mfoutput.mp4_fast_start interface.
 */
namespace {

struct swap_cleanup {
	const std::filesystem::path &path;
	const std::filesystem::path &temp_path;
	const std::filesystem::path &backup_path;
	bool active{};
	bool committed{};
	swap_cleanup(const std::filesystem::path &path_value, const std::filesystem::path &temp_path_value,
				 const std::filesystem::path &backup_path_value, bool active_value, bool committed_value) noexcept
		: path{path_value}, temp_path{temp_path_value}, backup_path{backup_path_value}, active{active_value},
		  committed{committed_value} {}
	swap_cleanup(const swap_cleanup &) = delete;
	swap_cleanup &operator=(const swap_cleanup &) = delete;
	swap_cleanup(swap_cleanup &&) = delete;
	swap_cleanup &operator=(swap_cleanup &&) = delete;
	~swap_cleanup() {
		if (not active or committed)
			return;
		std::error_code error;
		if (std::filesystem::exists(backup_path, error) and not std::filesystem::exists(path, error))
			std::filesystem::rename(backup_path, path, error);
		std::filesystem::remove(temp_path, error);
	}
};

bool relocate_moov_before_mdat_impl(const std::filesystem::path &path) {
	std::ifstream input{path, std::ios::binary};
	if (input.fail())
		return false;

	const std::uint64_t file_size{std::filesystem::file_size(path)};
	const std::vector<mp4_box> boxes{read_top_level_boxes(input, file_size)};

	const auto find_box{[&](std::array<char, 4> type) -> std::optional<mp4_box> {
		const std::vector<mp4_box>::const_iterator it{std::ranges::find(boxes, type, &mp4_box::type)};
		return it == boxes.end() ? std::nullopt : std::optional{*it};
	}};
	const std::optional<mp4_box> moov{find_box(std::array{'m', 'o', 'o', 'v'})};
	const std::optional<mp4_box> mdat{find_box(std::array{'m', 'd', 'a', 't'})};
	if (not moov.has_value() or not mdat.has_value())
		return false;
	// Reject anything the rewrite cannot account for exactly, before
	// touching the file: duplicate moov/mdat, size-0 moov/mdat (the
	// extent is implicit), or boxes not covering the whole file
	// (truncated or trailing data).
	const auto count_box{[&](std::array<char, 4> type) { return std::ranges::count(boxes, type, &mp4_box::type); }};
	if (count_box(std::array{'m', 'o', 'o', 'v'}) != 1 or count_box(std::array{'m', 'd', 'a', 't'}) != 1)
		return false;
	if (moov->extends_to_end or mdat->extends_to_end)
		return false;
	if (boxes.empty() or boxes.back().offset + boxes.back().size != file_size)
		return false;
	if (moov->offset < mdat->offset)
		return true;

	// Read moov and shift its chunk offsets by its own size: everything
	// from mdat onwards moves that far when moov is inserted before it.
	std::vector<unsigned char> moov_data(gsl::narrow<std::size_t>(moov->size));
	input.seekg(gsl::narrow<std::streamoff>(moov->offset));
	[[gsl::suppress("type.1",
					justification : "istream reads into a char buffer; moov bytes are parsed as unsigned char")]] input
		.read(reinterpret_cast<char *>(moov_data.data()), gsl::narrow<std::streamsize>(moov_data.size()));
	if (input.fail())
		return false;
	if (not adjust_chunk_offsets(moov_data, moov->size, file_size))
		return false;

	std::filesystem::path temp_path{path};
	temp_path += L".faststart.tmp";
	std::filesystem::path backup_path{path};
	backup_path += L".faststart.bak";
	if (std::filesystem::exists(temp_path) or std::filesystem::exists(backup_path))
		return false;
	swap_cleanup cleanup{path, temp_path, backup_path, true, false};
	{
		std::ofstream output{temp_path, std::ios::binary bitor std::ios::trunc};
		if (output.fail())
			return false;
		const bool ok{copy_range(input, output, 0,
								 mdat->offset) and[&]{[[gsl::suppress(
			"type.1",
			justification : "ostream writes from a char buffer; moov bytes are held as unsigned char")]] output
														  .write(reinterpret_cast<const char *>(moov_data.data()),
																 gsl::narrow<std::streamsize>(moov_data.size()));
		return static_cast<bool>(output);
	}
	() and copy_range(input, output, mdat->offset, moov->offset) and
		copy_range(input, output, moov->offset + moov->size, file_size)
};
output.flush();
const bool flushed{static_cast<bool>(output)};
output.close();
if (not ok or not flushed or std::filesystem::file_size(temp_path) != file_size) {
	std::filesystem::remove(temp_path);
	return false;
}
} // namespace
input.close();

// Replace the original, keeping a backup until the swap succeeds.
std::error_code error;
std::filesystem::rename(path, backup_path, error);
if (error) {
	std::filesystem::remove(temp_path);
	return false;
}
std::filesystem::rename(temp_path, path, error);
if (error) {
	std::filesystem::rename(backup_path, path, error);
	std::filesystem::remove(temp_path);
	return false;
}
cleanup.committed = true;
std::filesystem::remove(backup_path, error);
return true;
} // namespace mfoutput::mp4_fast_start

} // namespace

/**
 * \brief Implementation of mp4_fast_start::relocate_moov_before_mdat;
 * see the mfoutput.mp4_fast_start interface. Failures, including
 * filesystem exceptions, are reported as false with the original
 * left in place (swap_cleanup restores it during unwinding).
 */
bool relocate_moov_before_mdat(const std::filesystem::path &path) noexcept {
	try {
		return relocate_moov_before_mdat_impl(path);
	} catch (...) {
		return false;
	}
}
}
