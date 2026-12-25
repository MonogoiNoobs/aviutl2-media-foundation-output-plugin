/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Interface of the mfop.media_types module.
 */

module;

#define NOMINMAX
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include "aviutl2_sdk/logger2.h"

#pragma warning(push)
#pragma warning(disable: 26812)
#include <CppCoreCheck/Warnings.h>
#pragma warning(pop)

#pragma warning(push)
#pragma warning(disable: ALL_CPPCORECHECK_WARNINGS)
#pragma warning(disable: 26433 26434 26456 28182)
#include <wil/com.h>
#include <wil/stl.h>
#pragma warning(pop)

#define WINRT_LEAN_AND_MEAN
#include <winrt/base.h>

#include <chrono>

export module mfop.media_types;

import std;

namespace mfop::media_types {

export {
	/**
	 * \brief Video frame size in pixels.
	 */
	struct resolution {
		std::uint32_t width{};
		std::uint32_t height{};
	};

	/**
	 * \brief Frame rate as the rational rate/scale.
	 */
	struct frame_rate {
		std::uint32_t rate{};
		std::uint32_t scale{};
	};

	/**
	 * \brief One configured sink-writer stream and its input media type.
	 */
	struct stream {
		std::uint32_t index{};
		wil::com_ptr<IMFMediaType> input_media_type;
	};

	/**
	 * \brief The streams an output run uses; either side may be absent.
	 */
	struct stream_set {
		std::optional<stream> video;
		std::optional<stream> audio;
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
		resolution size;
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
	constexpr std::uint32_t get_pcm_block_alignment(std::uint32_t audio_ch) {
		return (audio_ch * 16) / 8;
	}

	/**
	 * \brief Duration of one frame at the media type frame rate.
	 */
	mf_time get_average_time_per_frame(IMFMediaType& media_type);

	/**
	 * \brief Builds the input media types for the media actually present.
	 */
	stream_set make_input_media_types(
		std::optional<video_input> video,
		std::optional<audio_input> audio,
		bool is_accelerated,
		bool is_asf
	);

	/**
	 * \brief Builds the encoded video output media type matching the input.
	 */
	wil::com_ptr<IMFMediaType> make_output_media_type(
		IMFMediaType& input_media_type,
		const winrt::guid& output_video_format,
		LOG_HANDLE& logger
	);

	/**
	 * \brief Builds the encoded audio output media type: WMA for ASF,
	 * AAC otherwise. \p output_bit_rate indexes the kbps choices.
	 */
	wil::com_ptr<IMFMediaType> make_output_media_type(
		IMFMediaType& input_media_type,
		std::int32_t output_bit_rate,
		bool is_asf
	);

	/**
	 * \brief Creates the sink writer for the output file.
	 */
	wil::com_ptr<IMFSinkWriter> make_sink_writer(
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
		std::int32_t output_bit_rate,
		stream_set& streams,
		const std::optional<wil::com_ptr<IMFMediaType>>& output_video_media_type,
		const std::optional<wil::com_ptr<IMFMediaType>>& output_audio_media_type,
		const std::optional<winrt::guid>& output_video_format,
		bool is_asf
	);

	/**
	 * \brief Allocates a media buffer sized from the input media type.
	 */
	wil::com_ptr<IMFMediaBuffer> make_media_buffer(
		IMFMediaType& input_media_type,
		mf_time duration,
		std::uint32_t minimal_length = 0,
		std::uint32_t minimal_alignment = MF_32_BYTE_ALIGNMENT
	);
}

}
