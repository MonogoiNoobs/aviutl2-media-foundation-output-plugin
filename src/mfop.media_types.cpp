/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Implementation of the mfop.media_types module.
 */

module;

#pragma warning(push)
#pragma warning(disable: 26812)
#include <CppCoreCheck/Warnings.h>
#pragma warning(pop)

#define NOMINMAX
#include <codecapi.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wmcodecdsp.h>

#include <gsl/narrow>
#include <gsl/pointers>
#include <gsl/span>

#include "aviutl2_sdk/logger2.h"

#pragma warning(push)
#pragma warning(disable: ALL_CPPCORECHECK_WARNINGS)
#pragma warning(disable: 26433 26434 26456 28182)
#include <wil/com.h>
#include <wil/resource.h>
#include <wil/stl.h>
#pragma warning(pop)

#define WINRT_LEAN_AND_MEAN
#include <winrt/base.h>

#include <chrono>
#include <ranges>

#pragma comment(lib, "Mfplat")
#pragma comment(lib, "Mfreadwrite")
#pragma comment(lib, "Mfuuid")
#pragma comment(lib, "windowsapp")

module mfop.media_types;

import std;

using namespace std;
using namespace std::chrono;
using namespace wil;

namespace mfop::media_types {

constexpr uint32_t audio_bits_per_sample{ 16 };

/**
 * \brief Extracts the FourCC from a Media Foundation video format GUID.
 */
constexpr uint32_t get_fourcc(const winrt::guid& video_format) {
	return video_format.Data1;
}

/**
 * \brief Input pixel format: NV12 for the hardware path, YUY2 otherwise.
 */
constexpr winrt::guid get_suitable_input_video_format(bool is_accelerated) {
	return is_accelerated ? MFVideoFormat_NV12 : MFVideoFormat_YUY2;
}

/**
 * \brief Reads the frame size from a video media type.
 */
resolution get_resolution(IMFMediaType& media_type) {
	resolution result{};
	THROW_IF_FAILED(MFGetAttributeSize(&media_type, MF_MT_FRAME_SIZE, &result.width, &result.height));
	return result;
}

/**
 * \brief Reads the frame rate from a video media type.
 */
frame_rate get_fps(IMFMediaType& media_type) {
	frame_rate result{};
	THROW_IF_FAILED(MFGetAttributeRatio(&media_type, MF_MT_FRAME_RATE, &result.rate, &result.scale));
	return result;
}

/**
 * \brief Duration of one frame at the media type frame rate.
 */
mf_time get_average_time_per_frame(IMFMediaType& media_type) {
	const frame_rate fps{ get_fps(media_type) };

	uint64_t result{};
	THROW_IF_FAILED(MFFrameRateToAverageTimePerFrame(fps.rate, fps.scale, &result));

	return mf_time{ gsl::narrow<int64_t>(result) };
}

/**
 * \brief Creates the D3D11 device used by hardware transforms.
 */
com_ptr<ID3D11Device> make_d3d11_device() {
	com_ptr<ID3D11Device> temp{};

	static constexpr array d3d_feature_levels{
		D3D_FEATURE_LEVEL_11_1,
		D3D_FEATURE_LEVEL_11_0,
		D3D_FEATURE_LEVEL_10_1,
		D3D_FEATURE_LEVEL_10_0,
		D3D_FEATURE_LEVEL_9_3,
		D3D_FEATURE_LEVEL_9_2,
		D3D_FEATURE_LEVEL_9_1
	};

	THROW_IF_FAILED(D3D11CreateDevice(
		nullptr,
		D3D_DRIVER_TYPE_HARDWARE,
		nullptr,
		D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
		d3d_feature_levels.data(),
		gsl::narrow<uint32_t>(d3d_feature_levels.size()),
		D3D11_SDK_VERSION,
		out_ptr(temp),
		nullptr,
		nullptr
	));

	return temp;
}

/**
 * \brief Creates the DXGI device manager bound to \p d3d11_device.
 */
com_ptr<IMFDXGIDeviceManager> make_d3d_manager(ID3D11Device& d3d11_device, LOG_HANDLE& logger) {
	logger.info(&logger, L"Preparing DirectX Video Acceleration...");

	com_ptr<IMFDXGIDeviceManager> dxgi_device_manager{};

	uint32_t reset_token{};
	THROW_IF_FAILED(MFCreateDXGIDeviceManager(&reset_token, out_ptr(dxgi_device_manager)));
	THROW_IF_FAILED(dxgi_device_manager->ResetDevice(&d3d11_device, reset_token));

	return dxgi_device_manager;
}

/**
 * \brief Creates an empty media type to fill in.
 */
com_ptr<IMFMediaType> make_media_type() {
	com_ptr<IMFMediaType> media_type{};
	THROW_IF_FAILED(MFCreateMediaType(out_ptr(media_type)));
	return media_type;
}

/**
 * \brief Enables quality-based VBR on VC-1/WMA encoder attributes.
 * \param quality Quality value from 1 to 100.
 */
void enable_vc1_qvba(IMFAttributes& attributes, uint32_t quality) {
	THROW_IF_FAILED(attributes.SetUINT32(MFPKEY_VBRENABLED.fmtid, true));
	THROW_IF_FAILED(attributes.SetUINT32(MFPKEY_CONSTRAIN_ENUMERATED_VBRQUALITY.fmtid, true));
	THROW_IF_FAILED(attributes.SetUINT32(MFPKEY_DESIRED_VBRQUALITY.fmtid, clamp(quality, 1u, 100u)));
}

/**
 * \brief Tags a video media type with the color space for its height:
 * BT.601 below 720 lines, BT.2020 from 2160, BT.709 between.
 * \param announce_to When set, the choice is also logged.
 */
void set_color_space_media_types(IMFMediaType& media_type, size_t height, LOG_HANDLE* announce_to = nullptr) {
	THROW_IF_FAILED(media_type.SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235));

	static constexpr auto is_4k{ [](size_t h) -> bool { return h >= 2160; } };
	static constexpr auto is_sd{ [](size_t h) -> bool { return h < 720; } };

	if (is_sd(height)) [[unlikely]] {
		if (announce_to) announce_to->info(announce_to, L"Color space desires BT.601.");
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_SMPTE170M));
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601));
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709));
	} else if (is_4k(height)) {
		if (announce_to) announce_to->info(announce_to, L"Color space desires BT.2020.");
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT2020));
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT2020_10));
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_2020));
	} else {
		if (announce_to) announce_to->info(announce_to, L"Color space desires BT.709.");
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709));
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709));
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709));
	}
}

/**
 * \brief Builds the uncompressed video input media type.
 */
com_ptr<IMFMediaType> make_input_media_type(resolution size, frame_rate fps, bool is_accelerated) {
	com_ptr<IMFMediaType> input_video_media_type{ make_media_type() };

	const auto [width, height] { size };
	const auto [rate, scale] { fps };
	THROW_IF_FAILED(input_video_media_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
	THROW_IF_FAILED(input_video_media_type->SetGUID(MF_MT_SUBTYPE, get_suitable_input_video_format(is_accelerated)));
	THROW_IF_FAILED(input_video_media_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
	THROW_IF_FAILED(input_video_media_type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, true));
	THROW_IF_FAILED(MFSetAttributeSize(input_video_media_type.get(), MF_MT_FRAME_SIZE, width, height));
	THROW_IF_FAILED(MFSetAttributeRatio(input_video_media_type.get(), MF_MT_FRAME_RATE, rate, scale));
	THROW_IF_FAILED(MFSetAttributeRatio(input_video_media_type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
	set_color_space_media_types(*input_video_media_type, height);

	return input_video_media_type;
}

/**
 * \brief Builds the PCM audio input media type.
 *
 * ASF output additionally needs the block alignment and average
 * byte rate spelled out.
 */
com_ptr<IMFMediaType> make_input_media_type(uint32_t channel_count, uint32_t sampling_rate, bool is_asf) {
	com_ptr<IMFMediaType> input_audio_media_type{ make_media_type() };

	THROW_IF_FAILED(input_audio_media_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
	THROW_IF_FAILED(input_audio_media_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM));
	THROW_IF_FAILED(input_audio_media_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, audio_bits_per_sample));
	THROW_IF_FAILED(input_audio_media_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sampling_rate));
	THROW_IF_FAILED(input_audio_media_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channel_count));
	THROW_IF_FAILED(input_audio_media_type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, true));

	if (is_asf) {
		const uint32_t block_alignment{ get_pcm_block_alignment(channel_count) };
		THROW_IF_FAILED(input_audio_media_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, block_alignment));
		THROW_IF_FAILED(input_audio_media_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, block_alignment * sampling_rate));
		THROW_IF_FAILED(input_audio_media_type->SetUINT32(MF_MT_AVG_BITRATE, sampling_rate * audio_bits_per_sample * channel_count));
	}

	return input_audio_media_type;
}

/**
 * \brief Builds the input media types for the media actually present.
 */
stream_set make_input_media_types(
	optional<video_input> video,
	optional<audio_input> audio,
	bool is_accelerated,
	bool is_asf
) {
	stream_set result;
	if (video.has_value()) {
		result.video = stream{ .input_media_type = make_input_media_type(
			video->size,
			video->fps,
			is_accelerated
		) };
	}
	if (audio.has_value()) {
		result.audio = stream{ .input_media_type = make_input_media_type(
			audio->channel_count,
			audio->sampling_rate,
			is_asf
		) };
	}
	return result;
}

/**
 * \brief Builds sink-writer attributes, wiring the D3D manager when
 * hardware acceleration is on.
 */
com_ptr<IMFAttributes> make_sink_writer_attributes(
	bool is_accelerated, IMFSinkWriterCallback& callback, LOG_HANDLE& logger
) {
	com_ptr<IMFAttributes> temp{};
	THROW_IF_FAILED(MFCreateAttributes(out_ptr(temp), 4));

	// The callback makes Finalize asynchronous and reports stream
	// errors; throttling is off because the video ring already gates
	// reuse on the processed count.
	THROW_IF_FAILED(temp->SetUnknown(MF_SINK_WRITER_ASYNC_CALLBACK, &callback));
	THROW_IF_FAILED(temp->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, true));

	if (is_accelerated) {
		com_ptr<ID3D11Device> d3d_device{ make_d3d11_device() };
		com_ptr<IMFDXGIDeviceManager> d3d_manager{ make_d3d_manager(*d3d_device, logger) };
		THROW_IF_FAILED(temp->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, true));
		THROW_IF_FAILED(temp->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, d3d_manager.get()));
	}

	return temp;
}

/**
 * \brief Creates the sink writer for the output file.
 */
com_ptr<IMFSinkWriter> make_sink_writer(
	zwstring_view output_name,
	bool is_accelerated,
	IMFSinkWriterCallback& callback,
	LOG_HANDLE& logger
) {
	const com_ptr<IMFAttributes> sink_writer_attributes{
		make_sink_writer_attributes(is_accelerated, callback, logger)
	};

	com_ptr<IMFSinkWriter> sink_writer{};
	THROW_IF_FAILED(
		MFCreateSinkWriterFromURL(
			str_raw_ptr(output_name),
			nullptr,
			sink_writer_attributes.get(),
			out_ptr(sink_writer)
		)
	);

	return sink_writer;
}

/**
 * \brief Builds the encoded video output media type matching the input.
 *
 * H.264 is pinned to the High profile; the HEVC level is chosen
 * from the picture size and pixel rate.
 */
com_ptr<IMFMediaType> make_output_media_type(IMFMediaType& input_media_type, const winrt::guid& output_video_format, LOG_HANDLE& logger) {
	const auto [width, height] { get_resolution(input_media_type) };
	const auto [rate, scale] { get_fps(input_media_type) };

	const com_ptr<IMFMediaType> temp{ make_media_type() };
	THROW_IF_FAILED(temp->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
	THROW_IF_FAILED(temp->SetGUID(MF_MT_SUBTYPE, output_video_format));
	THROW_IF_FAILED(MFSetAttributeSize(temp.get(), MF_MT_FRAME_SIZE, width, height));
	THROW_IF_FAILED(MFSetAttributeRatio(temp.get(), MF_MT_FRAME_RATE, rate, scale));
	THROW_IF_FAILED(temp->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
	set_color_space_media_types(*temp, height, &logger);

	switch (get_fourcc(output_video_format)) {
	[[likely]] case FCC('H264'):
		THROW_IF_FAILED(temp->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High));
		break;
	case FCC('HEVC'): {
		THROW_IF_FAILED(temp->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8));
		const uint64_t picture_size{ static_cast<uint64_t>(width) * height };
		const long double pixel_rate{ static_cast<long double>(picture_size) * rate / scale };
		const eAVEncH265VLevel level{
			picture_size > 35'651'584 or pixel_rate > 1'069'547'520.0L ? eAVEncH265VLevel6_2 :
			picture_size > 8'912'896 or pixel_rate > 267'386'880.0L ? eAVEncH265VLevel6_1 :
			eAVEncH265VLevel5_1
		};
		THROW_IF_FAILED(temp->SetUINT32(MF_MT_MPEG2_LEVEL, level));
	}
		[[fallthrough]];
	default:
		// This key is always ignored, but necessary.
		THROW_IF_FAILED(temp->SetUINT32(MF_MT_AVG_BITRATE, 12000000));
		break;
	}

	return temp;
}

/**
 * \brief Adds an output stream to the sink writer.
 * \return The stream index assigned by the sink writer.
 */
uint32_t configure_output(
	IMFSinkWriter& sink_writer,
	IMFMediaType& output_video_media_type
) {
	unsigned long video_index{};
	THROW_IF_FAILED(sink_writer.AddStream(&output_video_media_type, &video_index));

	return video_index;
}

/**
 * \brief Builds the encoded audio output media type: WMA for ASF,
 * AAC otherwise. \p output_bit_rate indexes the kbps choices.
 */
com_ptr<IMFMediaType> make_output_media_type(
	IMFMediaType& input_media_type,
	int32_t output_bit_rate,
	bool is_asf
) {
	const com_ptr<IMFMediaType> temp{ make_media_type() };

	THROW_IF_FAILED(temp->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
	THROW_IF_FAILED(temp->SetGUID(MF_MT_SUBTYPE, is_asf ? MFAudioFormat_WMAudioV9 : MFAudioFormat_AAC));
	THROW_IF_FAILED(temp->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, MFGetAttributeUINT32(&input_media_type, MF_MT_AUDIO_NUM_CHANNELS, 2)));
	THROW_IF_FAILED(temp->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, (3 + output_bit_rate) * 4000));
	THROW_IF_FAILED(temp->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, MFGetAttributeUINT32(&input_media_type, MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000)));
	THROW_IF_FAILED(temp->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, audio_bits_per_sample));

	return temp;
}

/**
 * \brief Sets the video input media type and encoder attributes:
 * quality-based rate control, CABAC for H.264, QVBA for VC-1.
 */
uint32_t configure_video_input(
	IMFSinkWriter& sink_writer,
	uint32_t index,
	uint32_t quality,
	const winrt::guid& output_video_format,
	IMFMediaType& input_video_media_type
) {
	com_ptr<IMFAttributes> encoder_attributes{};
	THROW_IF_FAILED(MFCreateAttributes(out_ptr(encoder_attributes), 5));

	switch (get_fourcc(output_video_format)) {
	default:
	[[likely]] case FCC('H264'):
		THROW_IF_FAILED(encoder_attributes->SetUINT32(CODECAPI_AVEncH264CABACEnable, true));
		[[fallthrough]];
	case FCC('HEVC'):
		THROW_IF_FAILED(encoder_attributes->SetUINT32(CODECAPI_AVEncMPVDefaultBPictureCount, 2));
		THROW_IF_FAILED(encoder_attributes->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_Quality));
		THROW_IF_FAILED(encoder_attributes->SetUINT32(CODECAPI_AVEncCommonQuality, quality));
		THROW_IF_FAILED(encoder_attributes->SetUINT32(CODECAPI_AVEncNumWorkerThreads, 0));
		THROW_IF_FAILED(encoder_attributes->SetUINT32(CODECAPI_AVLowLatencyMode, false));
		break;
	case FCC('WVC1'):
		THROW_IF_FAILED(encoder_attributes->SetUINT32(MFPKEY_COMPRESSIONOPTIMIZATIONTYPE.fmtid, 1));
		enable_vc1_qvba(*encoder_attributes, quality);
		break;
	}

	THROW_IF_FAILED(sink_writer.SetInputMediaType(index, &input_video_media_type, encoder_attributes.get()));

	return index;
}

/**
 * \brief Sets the audio input media type, with QVBA attributes for WMA.
 */
uint32_t configure_audio_input(
	IMFSinkWriter& sink_writer,
	uint32_t index,
	uint32_t quality,
	bool is_asf,
	IMFMediaType& input_audio_media_type
) {
	com_ptr<IMFAttributes> encoder_attributes{};

	if (is_asf) {
		THROW_IF_FAILED(MFCreateAttributes(out_ptr(encoder_attributes), 3));
		enable_vc1_qvba(*encoder_attributes, quality);
	}

	THROW_IF_FAILED(sink_writer.SetInputMediaType(index, &input_audio_media_type, encoder_attributes.get()));

	return index;
}

/**
 * \brief Adds and configures the video stream.
 * \return The stream index assigned by the sink writer.
 */
uint32_t configure_stream(
	IMFSinkWriter& sink_writer,
	uint32_t quality,
	IMFMediaType& input_media_type,
	IMFMediaType& output_media_type,
	const winrt::guid& output_video_format
) {
	const uint32_t index{ configure_output(sink_writer, output_media_type) };
	configure_video_input(sink_writer, index, quality, output_video_format, input_media_type);
	return index;
}

/**
 * \brief Adds and configures the audio stream.
 * \return The stream index assigned by the sink writer.
 */
uint32_t configure_stream(
	IMFSinkWriter& sink_writer,
	int32_t,
	uint32_t quality,
	IMFMediaType& input_media_type,
	IMFMediaType& output_media_type,
	bool is_asf
) {
	const uint32_t index{ configure_output(sink_writer, output_media_type) };
	configure_audio_input(sink_writer, index, quality, is_asf, input_media_type);
	return index;
}

/**
 * \brief Configures whichever of the video and audio streams exist,
 * recording their indexes in \p streams.
 */
void configure_streams(
	IMFSinkWriter& sink_writer,
	uint32_t quality,
	int32_t output_bit_rate,
	stream_set& streams,
	const optional<com_ptr<IMFMediaType>>& output_video_media_type,
	const optional<com_ptr<IMFMediaType>>& output_audio_media_type,
	const optional<winrt::guid>& output_video_format,
	bool is_asf
) {
	if (streams.video.has_value() and output_video_media_type.has_value() and output_video_format.has_value()) {
		streams.video->index = configure_stream(sink_writer, quality, *streams.video->input_media_type, *output_video_media_type.value(), output_video_format.value());
	}

	if (streams.audio.has_value() and output_audio_media_type.has_value()) {
		streams.audio->index = configure_stream(sink_writer, output_bit_rate, quality, *streams.audio->input_media_type, *output_audio_media_type.value(), is_asf);
	}
}

/**
 * \brief Allocates a media buffer sized from the input media type.
 */
com_ptr<IMFMediaBuffer> make_media_buffer(
	IMFMediaType& input_media_type,
	mf_time duration,
	uint32_t minimal_length,
	uint32_t minimal_alignment
) {
	com_ptr<IMFMediaBuffer> temp{};
	THROW_IF_FAILED(MFCreateMediaBufferFromMediaType(
		&input_media_type,
		duration.count(),
		minimal_length,
		minimal_alignment,
		out_ptr(temp)
	));
	return temp;
}

}
