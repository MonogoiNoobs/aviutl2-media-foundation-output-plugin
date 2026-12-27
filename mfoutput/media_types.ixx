/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Interface of the mfoutput.media_types module.
 */

module;

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <aviutl2_sdk/logger2.h>

#include <wil/com.h>
#include <wil/stl.h>

#include <winrt/base.h>

#include <chrono>

export module mfoutput.media_types;

import std;


namespace mfoutput::media_types {

export {
	/**
	 * \brief Audio bit rate choices; the enumerator value is the stored
	 * index and the dialog combo-box position.
	 */
	enum struct audio_bit_rate_choice {
		kbps_96,
		kbps_128,
		kbps_160,
		kbps_192
	};

	/**
	 * \brief Video frame size in pixels.
	 */
	struct video_resolution {
		std::uint32_t width{};
		std::uint32_t height{};
	};

	/**
	 * \brief Frame rate as the rational rate/scale.
	 */
	struct frame_rate {
		std::uint32_t rate{};
		std::uint32_t scale{ 1 };
	};

	/**
	 * \brief One configured sink-writer stream and its input media type.
	 */
	struct media_stream {
		std::uint32_t index{};
		wil::com_ptr<IMFMediaType> input_media_type;
	};

	/**
	 * \brief The streams an output run uses; either side may be absent.
	 */
	struct media_stream_set {
		std::optional<media_stream> video;
		std::optional<media_stream> audio;
	};

	/**
	 * \brief Media Foundation time: timestamps and durations in
	 * 100-nanosecond units.
	 */
	using mf_time = std::chrono::duration<std::int64_t, std::ratio<1, 10'000'000>>;

	/**
	 * \brief Video input description for make_input_media_types.
	 */
	struct video_input {
		video_resolution size;
		frame_rate fps;
	};

	/**
	 * \brief Audio input description for make_input_media_types.
	 */
	struct audio_input {
		std::uint32_t channel_count{};
		std::uint32_t sampling_rate{};
	};

	/**
	 * \brief Bytes per interleaved PCM sample frame.
	 */
	[[nodiscard]] constexpr std::uint32_t get_pcm_block_alignment(std::uint32_t channel_count) noexcept {
		return (channel_count * 16) / 8;
	}

	/**
	 * \brief Duration of one frame at the media type frame rate.
	 */
	[[nodiscard]] mf_time get_average_time_per_frame(IMFMediaType& media_type);

	/**
	 * \brief Builds the input media types for the media actually present.
	 */
	[[nodiscard]] media_stream_set make_input_media_types(
		std::optional<video_input> video,
		std::optional<audio_input> audio,
		bool is_accelerated,
		bool is_asf
	);

	/**
	 * \brief Builds the encoded video output media type matching the input.
	 */
	[[nodiscard]] wil::com_ptr<IMFMediaType> make_video_output_media_type(
		IMFMediaType& input_media_type,
		const winrt::guid& output_video_format,
		LOG_HANDLE& logger
	);

	/**
	 * \brief Builds the encoded audio output media type: WMA for ASF,
	 * AAC otherwise. \p output_bit_rate selects the kbps choice.
	 */
	[[nodiscard]] wil::com_ptr<IMFMediaType> make_audio_output_media_type(
		IMFMediaType& input_media_type,
		audio_bit_rate_choice output_bit_rate,
		bool is_asf
	);

	/**
	 * \brief A fresh GUID as text, for naming temporary files.
	 */
	[[nodiscard]] std::wstring make_guid_string();

	/**
	 * \brief Sink writer writing to a temporary file, with the byte
	 * stream that owns it; the caller removes the file when done.
	 */
	struct sink_writer_target {
		wil::com_ptr<IMFSinkWriter> sink_writer;
		wil::com_ptr<IMFByteStream> byte_stream;
		std::filesystem::path temp_path;
	};

	/**
	 * \brief Creates the sink writer writing to a temporary file; the
	 * output name only selects the container type.
	 */
	[[nodiscard]] sink_writer_target make_sink_writer(
		wil::zwstring_view output_name,
		bool is_accelerated,
		IMFSinkWriterCallback& callback,
		LOG_HANDLE& logger
	);

	/**
	 * \brief Configures whichever of the video and audio streams exist,
	 * recording their indexes in \p streams.
	 */
	void configure_streams(
		IMFSinkWriter& sink_writer,
		std::uint32_t quality,
		media_stream_set& streams,
		const std::optional<wil::com_ptr<IMFMediaType>>& output_video_media_type,
		const std::optional<wil::com_ptr<IMFMediaType>>& output_audio_media_type,
		const std::optional<winrt::guid>& output_video_format,
		bool is_asf
	);

	/**
	 * \brief Allocates a media buffer sized from the input media type.
	 */
	[[nodiscard]] wil::com_ptr<IMFMediaBuffer> make_media_buffer(
		IMFMediaType& input_media_type,
		mf_time duration,
		std::uint32_t minimum_length = 0,
		std::uint32_t minimum_alignment = MF_32_BYTE_ALIGNMENT
	);
}

}
