/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Interface of the mfoutput.media_types module.
 *
 * Every function here except get_pcm_block_alignment throws on
 * failure (wil::ResultException for HRESULT failures). Callers must
 * have COM initialized and Media Foundation started (MFStartup)
 * before calling, and must keep both alive while the returned
 * objects are in use. The acceleration and container_kind passed
 * across the calls of one output run must agree with each other;
 * nothing here checks that. Supported output extensions are .mp4
 * and .m4a (MP4) and .wmv and .wma (ASF); an unknown extension is
 * treated as .mp4.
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
	 * \brief Whether encoding uses the D3D11 hardware transform path.
	 *
	 * The choice is the caller's: hardware failure throws like any
	 * other failure here, with no fallback to the software path.
	 */
	enum struct acceleration { software, hardware };

	/**
	 * \brief Output container family: MP4 (AAC/H.264/HEVC) or ASF
	 * (WMA/VC-1). An unknown extension is treated as .mp4.
	 */
	enum struct container_kind { mp4, asf };

	/**
	 * \brief Audio bit rate choices; the enumerator value is the stored
	 * index and the dialog combo-box position.
	 */
	enum struct audio_bit_rate_choice { kbps_96, kbps_128, kbps_160, kbps_192 };

	/**
	 * \brief Bit rate of a choice in kbps; the one place the
	 * enumerator-to-rate mapping is spelled out.
	 */
	[[nodiscard]] constexpr std::uint32_t audio_bit_rate_kbps(audio_bit_rate_choice choice) noexcept {
		return 32u * (3u + static_cast<std::uint32_t>(choice));
	}

	/**
	 * \brief Encoder quality value, closed to [minimum, maximum] at
	 * construction; this is the one place the range is spelled out.
	 */
	struct video_quality_value {
		static constexpr std::int32_t minimum{1};
		static constexpr std::int32_t maximum{100};
		std::uint32_t value;

		template <std::integral Value>
		constexpr explicit video_quality_value(Value quality) noexcept
			: value{std::cmp_less(quality, minimum)		 ? static_cast<std::uint32_t>(minimum)
					: std::cmp_greater(quality, maximum) ? static_cast<std::uint32_t>(maximum)
														 : static_cast<std::uint32_t>(quality)} {}
	};

	/**
	 * \brief Video frame size in pixels.
	 */
	struct video_resolution {
		std::uint32_t width;
		std::uint32_t height;
	};

	/**
	 * \brief Frame rate as the rational rate/scale.
	 */
	struct frame_rate {
		std::uint32_t rate;
		std::uint32_t scale;
	};

	/**
	 * \brief One configured sink-writer stream and its input media type.
	 */
	struct media_stream {
		DWORD index{};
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
	 *
	 * The input is interleaved 16-bit PCM at \c channel_count
	 * channels and \c sampling_rate Hz; both must be positive, and
	 * the MP4/AAC path additionally requires 44100 or 48000 Hz and
	 * 1, 2, or 6 channels.
	 */
	struct audio_input {
		std::uint32_t channel_count;
		std::uint32_t sampling_rate;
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
	[[nodiscard]] mf_time get_average_time_per_frame(IMFMediaType &media_type);

	/**
	 * \brief Builds the input media types for the media actually present.
	 */
	[[nodiscard]] media_stream_set make_input_media_types(std::optional<video_input> video,
														  std::optional<audio_input> audio,
														  acceleration acceleration_mode, container_kind container);

	/**
	 * \brief Builds the encoded video output media type matching the input.
	 */
	[[nodiscard]] wil::com_ptr<IMFMediaType> make_video_output_media_type(IMFMediaType &input_media_type,
																		  const winrt::guid &output_video_format,
																		  LOG_HANDLE &logger);

	/**
	 * \brief Builds the encoded audio output media type: WMA for ASF,
	 * AAC otherwise. \p output_bit_rate selects the kbps choice.
	 */
	[[nodiscard]] wil::com_ptr<IMFMediaType> make_audio_output_media_type(IMFMediaType &input_media_type,
																		  audio_bit_rate_choice output_bit_rate,
																		  container_kind container);

	/**
	 * \brief A temporary file path: \p prefix, a fresh GUID, and
	 * the .tmp suffix, in \p directory.
	 */
	[[nodiscard]] std::filesystem::path make_temp_path(const std::filesystem::path &directory,
													   std::wstring_view prefix);

	/**
	 * \brief Sink writer writing to a temporary file, with the byte
	 * stream that owns it; the caller removes the file when done.
	 */
	struct sink_writer_target {
		wil::com_ptr<IMFSinkWriter> sink_writer;
		wil::com_ptr<IMFByteStream> byte_stream;
		std::filesystem::path temp_path;

		sink_writer_target(wil::com_ptr<IMFSinkWriter> sink_writer_in, wil::com_ptr<IMFByteStream> byte_stream_in,
						   std::filesystem::path temp_path_in) noexcept
			: sink_writer{std::move(sink_writer_in)}, byte_stream{std::move(byte_stream_in)},
			  temp_path{std::move(temp_path_in)} {}

		sink_writer_target(const sink_writer_target &) = delete;
		sink_writer_target &operator=(const sink_writer_target &) = delete;

		// Moving transfers the removal duty: the source temp_path is
		// emptied so only the destination owner deletes the file.
		sink_writer_target(sink_writer_target &&other) noexcept
			: sink_writer{std::move(other.sink_writer)}, byte_stream{std::move(other.byte_stream)},
			  temp_path{std::move(other.temp_path)} {
			other.temp_path.clear();
		}
		sink_writer_target &operator=(sink_writer_target &&other) noexcept {
			if (this != &other) {
				sink_writer = std::move(other.sink_writer);
				byte_stream = std::move(other.byte_stream);
				temp_path = std::move(other.temp_path);
				other.temp_path.clear();
			}
			return *this;
		}
	};

	/**
	 * \brief Creates the sink writer writing to a temporary file; the
	 * output name only selects the container type.
	 */
	[[nodiscard]] sink_writer_target make_sink_writer(wil::nonnull_zwstring_view output_name,
													  acceleration acceleration_mode, IMFSinkWriterCallback &callback,
													  LOG_HANDLE &logger);

	/**
	 * \brief Configures whichever of the video and audio streams exist,
	 * recording their indexes in \p streams.
	 *
	 * \p quality always drives the
	 * video encoder, and it drives the audio encoder only for ASF
	 * (WMA quality VBR); AAC audio ignores it.
	 */
	void configure_streams(IMFSinkWriter &sink_writer, video_quality_value quality, media_stream_set &streams,
						   const std::optional<wil::com_ptr<IMFMediaType>> &output_video_media_type,
						   const std::optional<wil::com_ptr<IMFMediaType>> &output_audio_media_type,
						   const std::optional<winrt::guid> &output_video_format, container_kind container);

	/**
	 * \brief Allocates a media buffer sized from the input media type.
	 *
	 * \p duration sizes the buffer from the media type;
	 * \p minimum_length (bytes, 0 for none) and \p minimum_alignment
	 * (an MF alignment constant) are lower bounds passed through to
	 * MFCreateMediaBufferFromMediaType.
	 */
	[[nodiscard]] wil::com_ptr<IMFMediaBuffer> make_media_buffer(IMFMediaType &input_media_type, mf_time duration,
																 DWORD minimum_length = 0,
																 DWORD minimum_alignment = MF_32_BYTE_ALIGNMENT);
}

} // namespace mfoutput::media_types
