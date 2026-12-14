/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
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
#include "aviutl2_sdk/output2.h"

#pragma warning(push)
#pragma warning(disable: ALL_CPPCORECHECK_WARNINGS)
#pragma warning(disable: 26433 26434 26456 28182)
#include <wil/com.h>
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

module mfop;

import :core;

import std;

using namespace std;
using namespace std::chrono;
using namespace std::literals;

using namespace wil;

namespace mfop {

constexpr auto audio_bits_per_sample{ 16 };

struct resolution {
	uint32_t width{};
	uint32_t height{};
};

struct frame_rate {
	uint32_t rate{};
	uint32_t scale{};
};

struct stream {
	uint32_t index{};
	com_ptr<IMFMediaType> input_media_type;
};

struct stream_set {
	optional<stream> video;
	optional<stream> audio;
};

using writable_byte_span = gsl::span<std::byte>;
using byte_span = gsl::span<const std::byte>;

// Media Foundation timestamps and durations are in 100-nanosecond units.
using mf_time = duration<int64_t, ratio<1, 10'000'000>>;

// One output run: a begun sink writer, its configured streams, and
// whether Finalize has already run. Finalize stays an explicit call
// because its failure has to be reported; abort() is the scope-guard
// path for every other exit.
struct output_session {
	com_ptr<IMFSinkWriter> sink_writer;
	stream_set streams;
	mf_time video_duration{};
	bool finalized{ false };

	bool write_video(const OUTPUT_INFO& oip, int32_t frame, bool is_accelerated);
	bool write_audio(const OUTPUT_INFO& oip, int32_t sample, bool report_progress);
	void end_video_segment();
	void end_audio_segment();
	HRESULT finalize();
	void abort(LOG_HANDLE& logger) noexcept;
};

struct sample_buffer {
	uint32_t index{};
	com_ptr<IMFMediaBuffer> buffer;
	mf_time time{}, duration{};
};

constexpr auto has_video(integral auto flag) {
	return cmp_not_equal(flag bitand OUTPUT_INFO::FLAG_VIDEO, 0);
}

constexpr auto has_audio(integral auto flag) {
	return cmp_not_equal(flag bitand OUTPUT_INFO::FLAG_AUDIO, 0);
}

constexpr auto has_any_input(integral auto flag) {
	return has_video(flag) or has_audio(flag);
}

constexpr auto is_audio_extension(const filesystem::path& extension) {
	return extension == ".wma" or extension == ".m4a";
}

auto get_lower_extension(const filesystem::path& path) {
	auto extension{ path.extension().wstring() };
	ranges::transform(extension, extension.begin(), [](wchar_t c) {
		return gsl::narrow<wchar_t>(towlower(c));
	});
	return filesystem::path{ extension };
}

constexpr auto get_fourcc(const winrt::guid& video_format) {
	return video_format.Data1;
}

constexpr auto get_pcm_block_alignment(
	uint32_t audio_ch,
	uint32_t bit = audio_bits_per_sample
) {
	return (audio_ch * bit) / 8;
}

constexpr winrt::guid get_suitable_input_video_format(bool is_accelerated) {
	return is_accelerated ? MFVideoFormat_NV12 : MFVideoFormat_YUY2;
}

auto get_resolution(IMFMediaType& media_type) {
	resolution result{};
	winrt::check_hresult(MFGetAttributeSize(&media_type, MF_MT_FRAME_SIZE, &result.width, &result.height));
	return result;
}

auto get_fps(IMFMediaType& media_type) {
	frame_rate result{};
	winrt::check_hresult(MFGetAttributeRatio(&media_type, MF_MT_FRAME_RATE, &result.rate, &result.scale));
	return result;
}

auto get_average_time_per_frame(IMFMediaType& media_type) {
	const auto fps{ get_fps(media_type) };

	uint64_t result{};
	winrt::check_hresult(MFFrameRateToAverageTimePerFrame(fps.rate, fps.scale, &result));

	return mf_time{ gsl::narrow<int64_t>(result) };
}

constexpr winrt::guid get_suitable_output_video_format_guid(
	const filesystem::path& extension,
	bool is_hevc_preferable
) {
	if (extension == ".mp4") [[likely]] return is_hevc_preferable ? MFVideoFormat_HEVC : MFVideoFormat_H264;
	if (extension == ".wmv") return MFVideoFormat_WVC1;
	return MFVideoFormat_H264;
}

writable_byte_span to_byte_span(gsl::strict_not_null<void*> begin, size_t size) {
	using std::byte;
	auto ptr{ start_lifetime_as_array<byte>(begin, size) };
	return { ptr, size };
}

byte_span get_input_span(const OUTPUT_INFO& oip, int32_t frame) {
	auto ptr{ oip.func_get_video(frame, FCC('YUY2')) };
	const auto size{ 2uz * oip.w * oip.h };
	const auto ptr_not_null{ gsl::make_strict_not_null(ptr) };
	return to_byte_span(ptr_not_null, size);
}

byte_span get_input_span(const OUTPUT_INFO& oip, int32_t n, int32_t max_samples) {
	int32_t actual_samples{};
	auto ptr{ oip.func_get_audio(n, max_samples, &actual_samples, WAVE_FORMAT_PCM) };
	if (actual_samples <= 0) return {};

	const auto ptr_not_null{ gsl::make_strict_not_null(ptr) };
	const auto byte_count{ gsl::narrow<size_t>(actual_samples) * get_pcm_block_alignment(oip.audio_ch) };
	return to_byte_span(ptr_not_null, byte_count);
}

auto make_d3d11_device() {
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

	winrt::check_hresult(D3D11CreateDevice(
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

auto make_d3d_manager(ID3D11Device& d3d11_device, LOG_HANDLE& logger) {
	logger.info(&logger, L"Preparing DirectX Video Acceleration...");

	com_ptr<IMFDXGIDeviceManager> dxgi_device_manager{};

	uint32_t reset_token{};
	winrt::check_hresult(MFCreateDXGIDeviceManager(&reset_token, out_ptr(dxgi_device_manager)));
	winrt::check_hresult(dxgi_device_manager->ResetDevice(&d3d11_device, reset_token));

	return dxgi_device_manager;
}

auto set_mp4_container(IMFAttributes& attr) {
	winrt::check_hresult(attr.SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4));
}

auto make_media_type() {
	com_ptr<IMFMediaType> media_type{};
	winrt::check_hresult(MFCreateMediaType(out_ptr(media_type)));
	return media_type;
}

auto enable_vc1_qvba(IMFAttributes& attributes, uint32_t quality) {
	winrt::check_hresult(attributes.SetUINT32(MFPKEY_VBRENABLED.fmtid, true));
	winrt::check_hresult(attributes.SetUINT32(MFPKEY_CONSTRAIN_ENUMERATED_VBRQUALITY.fmtid, true));
	winrt::check_hresult(attributes.SetUINT32(MFPKEY_DESIRED_VBRQUALITY.fmtid, quality));
}

auto set_color_space_media_types(IMFMediaType& media_type, size_t height, LOG_HANDLE* announce_to = nullptr) {
	winrt::check_hresult(media_type.SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235));

	static constexpr auto is_4k{ [](size_t h) { return h >= 2160; } };
	static constexpr auto is_sd{ [](size_t h) { return h < 720; } };

	if (is_sd(height)) [[unlikely]] {
		if (announce_to) announce_to->info(announce_to, L"Color space desires BT.601.");
		winrt::check_hresult(media_type.SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_SMPTE170M));
		winrt::check_hresult(media_type.SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601));
		winrt::check_hresult(media_type.SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709));
	} else if (is_4k(height)) {
		if (announce_to) announce_to->info(announce_to, L"Color space desires BT.2020.");
		winrt::check_hresult(media_type.SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT2020));
		winrt::check_hresult(media_type.SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT2020_10));
		winrt::check_hresult(media_type.SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_2020));
	} else {
		if (announce_to) announce_to->info(announce_to, L"Color space desires BT.709.");
		winrt::check_hresult(media_type.SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709));
		winrt::check_hresult(media_type.SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709));
		winrt::check_hresult(media_type.SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709));
	}
}

auto make_input_media_type(resolution size, frame_rate fps, bool is_accelerated) {
	auto input_video_media_type{ make_media_type() };

	const auto [width, height] { size };
	const auto [rate, scale] { fps };
	winrt::check_hresult(input_video_media_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
	winrt::check_hresult(input_video_media_type->SetGUID(MF_MT_SUBTYPE, get_suitable_input_video_format(is_accelerated)));
	winrt::check_hresult(input_video_media_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
	winrt::check_hresult(input_video_media_type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, true));
	winrt::check_hresult(MFSetAttributeSize(input_video_media_type.get(), MF_MT_FRAME_SIZE, width, height));
	winrt::check_hresult(MFSetAttributeRatio(input_video_media_type.get(), MF_MT_FRAME_RATE, rate, scale));
	winrt::check_hresult(MFSetAttributeRatio(input_video_media_type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
	set_color_space_media_types(*input_video_media_type, height);

	return input_video_media_type;
}

auto make_input_media_type(uint32_t channel_count, uint32_t sampling_rate, bool is_asf) {
	auto input_audio_media_type{ make_media_type() };

	winrt::check_hresult(input_audio_media_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
	winrt::check_hresult(input_audio_media_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM));
	winrt::check_hresult(input_audio_media_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, audio_bits_per_sample));
	winrt::check_hresult(input_audio_media_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sampling_rate));
	winrt::check_hresult(input_audio_media_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channel_count));
	winrt::check_hresult(input_audio_media_type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, true));

	if (is_asf) {
		const auto block_alignment{ get_pcm_block_alignment(channel_count) };
		winrt::check_hresult(input_audio_media_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, block_alignment));
		winrt::check_hresult(input_audio_media_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, block_alignment * sampling_rate));
		winrt::check_hresult(input_audio_media_type->SetUINT32(MF_MT_AVG_BITRATE, sampling_rate * audio_bits_per_sample * channel_count));
	}

	return input_audio_media_type;
}

stream_set make_input_media_types(
	const OUTPUT_INFO& oip,
	optional<winrt::guid> output_video_format,
	bool is_accelerated = false,
	bool is_wma = false
) {
	const auto is_asf{ is_wma };

	stream_set result;
	if (has_video(oip.flag) and output_video_format.has_value()) {
		result.video = stream{ .input_media_type = make_input_media_type(
			{ gsl::narrow<uint32_t>(oip.w), gsl::narrow<uint32_t>(oip.h) },
			{ gsl::narrow<uint32_t>(oip.rate), gsl::narrow<uint32_t>(oip.scale) },
			is_accelerated
		) };
	}
	if (has_audio(oip.flag)) {
		result.audio = stream{ .input_media_type = make_input_media_type(
			gsl::narrow<uint32_t>(oip.audio_ch),
			gsl::narrow<uint32_t>(oip.audio_rate),
			is_asf
		) };
	}
	return result;
}

auto send_sample(IMFSinkWriter& sink_writer, sample_buffer data) {
	const auto sample{ [&] {
		com_ptr<IMFSample> temp{};
		winrt::check_hresult(MFCreateSample(out_ptr(temp)));
		winrt::check_hresult(temp->AddBuffer(data.buffer.get()));
		winrt::check_hresult(temp->SetSampleTime(data.time.count()));
		winrt::check_hresult(temp->SetSampleDuration(data.duration.count()));
		return temp;
	}() };

	winrt::check_hresult(sink_writer.WriteSample(data.index, sample.get()));
}

auto make_sink_writer_attributes(bool is_accelerated, bool is_mp4, LOG_HANDLE& logger) {
	com_ptr<IMFAttributes> temp{};
	winrt::check_hresult(MFCreateAttributes(out_ptr(temp), 4));

	// Throttling stays enabled: samples are interleaved by timestamp,
	// so WriteSample blocking is the backpressure that keeps raw
	// frames from queueing without bound when the encoder is slower
	// than frame rendering (software encoding in particular).

	if (is_mp4) [[likely]] set_mp4_container(*temp);

	if (is_accelerated) {
		auto d3d_device{ make_d3d11_device() };
		auto d3d_manager{ make_d3d_manager(*d3d_device, logger) };
		winrt::check_hresult(temp->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, true));
		winrt::check_hresult(temp->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, d3d_manager.get()));
	}

	return temp;
}

auto make_sink_writer(
	zwstring_view output_name,
	bool is_accelerated,
	bool is_mp4,
	LOG_HANDLE& logger
) {
	const auto sink_writer_attributes{ make_sink_writer_attributes(is_accelerated, is_mp4, logger) };

	com_ptr<IMFSinkWriter> sink_writer{};
	winrt::check_hresult(
		MFCreateSinkWriterFromURL(
			str_raw_ptr(output_name),
			nullptr,
			sink_writer_attributes.get(),
			out_ptr(sink_writer)
		)
	);

	return sink_writer;
}

auto make_output_media_type(IMFMediaType& input_media_type, const winrt::guid& output_video_format, LOG_HANDLE& logger) {
	const auto [width, height] { get_resolution(input_media_type) };
	const auto [rate, scale] { get_fps(input_media_type) };

	const auto temp{ make_media_type() };
	winrt::check_hresult(temp->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
	winrt::check_hresult(temp->SetGUID(MF_MT_SUBTYPE, output_video_format));
	winrt::check_hresult(MFSetAttributeSize(temp.get(), MF_MT_FRAME_SIZE, width, height));
	winrt::check_hresult(MFSetAttributeRatio(temp.get(), MF_MT_FRAME_RATE, rate, scale));
	winrt::check_hresult(temp->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
	set_color_space_media_types(*temp, height, &logger);

	switch (get_fourcc(output_video_format)) {
	[[likely]] case FCC('H264'):
		winrt::check_hresult(temp->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High));
		break;
	case FCC('HEVC'): {
		winrt::check_hresult(temp->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8));
		const auto picture_size{ static_cast<uint64_t>(width) * height };
		const auto pixel_rate{ static_cast<long double>(picture_size) * rate / scale };
		const auto level{
			picture_size > 35'651'584 or pixel_rate > 1'069'547'520.0L ? eAVEncH265VLevel6_2 :
			picture_size > 8'912'896 or pixel_rate > 267'386'880.0L ? eAVEncH265VLevel6_1 :
			eAVEncH265VLevel5_1
		};
		winrt::check_hresult(temp->SetUINT32(MF_MT_MPEG2_LEVEL, level));
	}
		[[fallthrough]];
	default:
		// This key is always ignored, but necessary.
		winrt::check_hresult(temp->SetUINT32(MF_MT_AVG_BITRATE, 12000000));
		break;
	}

	return temp;
}

uint32_t configure_output(
	IMFSinkWriter& sink_writer,
	IMFMediaType& output_video_media_type
) {
	unsigned long video_index{};
	winrt::check_hresult(sink_writer.AddStream(&output_video_media_type, &video_index));

	return video_index;
}

auto make_output_media_type(
	IMFMediaType& input_media_type,
	integral auto output_bit_rate,
	bool is_wma
) {
	const auto temp{ make_media_type() };

	winrt::check_hresult(temp->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
	winrt::check_hresult(temp->SetGUID(MF_MT_SUBTYPE, is_wma ? MFAudioFormat_WMAudioV9 : MFAudioFormat_AAC));
	winrt::check_hresult(temp->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, MFGetAttributeUINT32(&input_media_type, MF_MT_AUDIO_NUM_CHANNELS, 2)));
	winrt::check_hresult(temp->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, (3 + output_bit_rate) * 4000));
	winrt::check_hresult(temp->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, MFGetAttributeUINT32(&input_media_type, MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000)));
	winrt::check_hresult(temp->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, audio_bits_per_sample));

	return temp;
}

auto configure_video_input(
	IMFSinkWriter& sink_writer,
	uint32_t index,
	uint32_t quality,
	const winrt::guid& output_video_format,
	IMFMediaType& input_video_media_type
) {
	com_ptr<IMFAttributes> encoder_attributes{};
	winrt::check_hresult(MFCreateAttributes(out_ptr(encoder_attributes), 5));

	switch (get_fourcc(output_video_format)) {
	default:
	[[likely]] case FCC('H264'):
		winrt::check_hresult(encoder_attributes->SetUINT32(CODECAPI_AVEncH264CABACEnable, true));
		[[fallthrough]];
	case FCC('HEVC'):
		winrt::check_hresult(encoder_attributes->SetUINT32(CODECAPI_AVEncMPVDefaultBPictureCount, 2));
		winrt::check_hresult(encoder_attributes->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_Quality));
		winrt::check_hresult(encoder_attributes->SetUINT32(CODECAPI_AVEncCommonQuality, quality));
		winrt::check_hresult(encoder_attributes->SetUINT32(CODECAPI_AVEncNumWorkerThreads, 0));
		winrt::check_hresult(encoder_attributes->SetUINT32(CODECAPI_AVLowLatencyMode, false));
		break;
	case FCC('WVC1'):
		winrt::check_hresult(encoder_attributes->SetUINT32(MFPKEY_COMPRESSIONOPTIMIZATIONTYPE.fmtid, 1));
		enable_vc1_qvba(*encoder_attributes, quality);
		break;
	}

	winrt::check_hresult(sink_writer.SetInputMediaType(index, &input_video_media_type, encoder_attributes.get()));

	return index;
}

auto configure_audio_input(
	IMFSinkWriter& sink_writer,
	uint32_t index,
	uint32_t quality,
	bool is_wma,
	IMFMediaType& input_audio_media_type
) {
	com_ptr<IMFAttributes> encoder_attributes{};

	if (is_wma) {
		winrt::check_hresult(MFCreateAttributes(out_ptr(encoder_attributes), 3));
		enable_vc1_qvba(*encoder_attributes, quality);
	}

	winrt::check_hresult(sink_writer.SetInputMediaType(index, &input_audio_media_type, encoder_attributes.get()));

	return index;
}

auto configure_stream(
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

auto configure_stream(
	IMFSinkWriter& sink_writer,
	integral auto,
	uint32_t quality,
	IMFMediaType& input_media_type,
	IMFMediaType& output_media_type,
	bool is_wma
) {
	const uint32_t index{ configure_output(sink_writer, output_media_type) };
	configure_audio_input(sink_writer, index, quality, is_wma, input_media_type);
	return index;
}

auto configure_streams(
	IMFSinkWriter& sink_writer,
	uint32_t quality,
	integral auto output_bit_rate,
	stream_set& streams,
	const optional<com_ptr<IMFMediaType>>& output_video_media_type,
	const optional<com_ptr<IMFMediaType>>& output_audio_media_type,
	const optional<winrt::guid>& output_video_format,
	bool is_wma
) {
	if (streams.video.has_value() and output_video_media_type.has_value() and output_video_format.has_value()) {
		streams.video->index = configure_stream(sink_writer, quality, *streams.video->input_media_type, *output_video_media_type.value(), output_video_format.value());
	}

	if (streams.audio.has_value() and output_audio_media_type.has_value()) {
		streams.audio->index = configure_stream(sink_writer, output_bit_rate, quality, *streams.audio->input_media_type, *output_audio_media_type.value(), is_wma);
	}
}

output_session make_initialized_sink_writer(
	const OUTPUT_INFO& oip,
	const configure::output_configuration& configuration,
	LOG_HANDLE& logger
) {
	optional<winrt::guid> output_video_format;

	const auto extension{ get_lower_extension(filesystem::path{ oip.savefile }) };
	const auto is_wma{ extension == ".wmv" or extension == ".wma" };
	const auto is_mp4{ extension == ".mp4" or extension == ".m4a" };

	if (has_video(oip.flag) and not is_audio_extension(extension))
		output_video_format = get_suitable_output_video_format_guid(extension, configuration.is_hevc_preferable);

	auto streams{ make_input_media_types(oip, output_video_format, configuration.is_accelerated, is_wma) };

	optional<com_ptr<IMFMediaType>> output_video_media_type;
	if (streams.video.has_value() and output_video_format.has_value())
		output_video_media_type = make_output_media_type(*streams.video->input_media_type, output_video_format.value(), logger);

	optional<com_ptr<IMFMediaType>> output_audio_media_type;
	if (streams.audio.has_value())
		output_audio_media_type = make_output_media_type(*streams.audio->input_media_type, configuration.audio_bit_rate, is_wma);

	auto sink_writer{ make_sink_writer(oip.savefile, configuration.is_accelerated, is_mp4, logger) };

	configure_streams(*sink_writer, configuration.video_quality, configuration.audio_bit_rate, streams, output_video_media_type, output_audio_media_type, output_video_format, is_wma);

	winrt::check_hresult(sink_writer->BeginWriting());

	return { .sink_writer = move(sink_writer), .streams = move(streams) };
}

auto make_media_buffer(
	IMFMediaType& input_media_type,
	mf_time duration,
	uint32_t minimal_length = 0,
	uint32_t minimal_alignment = MF_32_BYTE_ALIGNMENT
) {
	com_ptr<IMFMediaBuffer> temp{};
	winrt::check_hresult(MFCreateMediaBufferFromMediaType(
		&input_media_type,
		duration.count(),
		minimal_length,
		minimal_alignment,
		out_ptr(temp)
	));
	return temp;
}

auto copy_frame(const OUTPUT_INFO& oip, IMFMediaBuffer& buffer, byte_span pixels, bool is_nv12) {
	auto video_2d_buffer{ com_query<IMF2DBuffer2>(&buffer) };

	unsigned char* scanline{};
	unsigned char* buffer_begin{};
	long stride{};
	unsigned long buffer_size{};

	winrt::check_hresult(video_2d_buffer->Lock2DSize(MF2DBuffer_LockFlags_Write, &scanline, &stride, &buffer_begin, &buffer_size));
	auto defer{ scope_exit([&] { winrt::check_hresult(video_2d_buffer->Unlock2D()); }) };

	const auto w{ gsl::narrow<size_t>(oip.w) };
	const auto h{ gsl::narrow<size_t>(oip.h) };
	if (w == 0 or h == 0 or pixels.size() != 2uz * w * h or (is_nv12 and (w % 2 != 0 or h % 2 != 0)))
		throw winrt::hresult_invalid_argument{ L"Frame size does not match the format" };

	const auto buffer_begin_addr{ reinterpret_cast<intptr_t>(buffer_begin) };
	const auto buffer_end_addr{ buffer_begin_addr + buffer_size };

	// MFCopyImage copies one plane and knows nothing about the size of
	// the destination buffer, so check the extent before handing over.
	auto copy_plane{ [&](byte_span src, size_t row_bytes, size_t rows, size_t dest_row_offset) {
		if (stride == 0 or gsl::narrow<size_t>(abs(stride)) < row_bytes)
			throw winrt::hresult_invalid_argument{ L"2D buffer stride is smaller than a row" };
		if (src.size() != row_bytes * rows)
			throw winrt::hresult_invalid_argument{ L"Plane size does not match its dimensions" };

		const auto first_row{ reinterpret_cast<intptr_t>(scanline) + gsl::narrow<intptr_t>(dest_row_offset) * stride };
		const auto last_row{ first_row + gsl::narrow<intptr_t>(rows - 1) * stride };
		const auto low{ first_row < last_row ? first_row : last_row };
		const auto high{ (first_row < last_row ? last_row : first_row) + gsl::narrow<intptr_t>(row_bytes) };
		if (low < buffer_begin_addr or high > buffer_end_addr)
			throw winrt::hresult_out_of_bounds{ L"2D buffer is smaller than the frame" };

		winrt::check_hresult(MFCopyImage(
			reinterpret_cast<unsigned char*>(first_row),
			stride,
			reinterpret_cast<const unsigned char*>(src.data()),
			gsl::narrow<LONG>(row_bytes),
			gsl::narrow<DWORD>(row_bytes),
			gsl::narrow<DWORD>(rows)
		));
	} };

	if (is_nv12) {
		// Convert YUY2 straight into the locked NV12 planes instead of
		// building an intermediate frame and copying it over.
		const auto* const __restrict src{ reinterpret_cast<const unsigned char*>(pixels.data()) };

		auto check_plane{ [&](size_t row_bytes, size_t rows, size_t dest_row_offset) {
			if (stride == 0 or gsl::narrow<size_t>(abs(stride)) < row_bytes)
				throw winrt::hresult_invalid_argument{ L"2D buffer stride is smaller than a row" };

			const auto first_row{ reinterpret_cast<intptr_t>(scanline) + gsl::narrow<intptr_t>(dest_row_offset) * stride };
			const auto last_row{ first_row + gsl::narrow<intptr_t>(rows - 1) * stride };
			const auto low{ first_row < last_row ? first_row : last_row };
			const auto high{ (first_row < last_row ? last_row : first_row) + gsl::narrow<intptr_t>(row_bytes) };
			if (low < buffer_begin_addr or high > buffer_end_addr)
				throw winrt::hresult_out_of_bounds{ L"2D buffer is smaller than the frame" };

			return reinterpret_cast<unsigned char*>(first_row);
		} };

		// Deinterleave one YUY2 row into a plane row, taking the bytes
		// at the given offset (0 for Y, 1 for UV). The auto-vectorizer
		// refuses the strided access (reason 1203), so shuffle
		// explicitly: two 16-byte loads hold 16 pixels, and PSHUFB
		// gathers the wanted bytes into the low half of each.
		auto convert_row{ [w](const unsigned char* __restrict src_row, unsigned char* __restrict dest_row, size_t offset) {
			const auto mask{ _mm_setr_epi8(
				gsl::narrow<char>(offset + 0), gsl::narrow<char>(offset + 2),
				gsl::narrow<char>(offset + 4), gsl::narrow<char>(offset + 6),
				gsl::narrow<char>(offset + 8), gsl::narrow<char>(offset + 10),
				gsl::narrow<char>(offset + 12), gsl::narrow<char>(offset + 14),
				-1, -1, -1, -1, -1, -1, -1, -1
			) };

			size_t x{};
			for (; x + 16 <= w; x += 16) {
				const auto first{ _mm_loadu_si128(reinterpret_cast<const __m128i*>(src_row + 2 * x)) };
				const auto second{ _mm_loadu_si128(reinterpret_cast<const __m128i*>(src_row + 2 * x + 16)) };
				const auto packed{ _mm_unpacklo_epi64(
					_mm_shuffle_epi8(first, mask),
					_mm_shuffle_epi8(second, mask)
				) };
				_mm_storeu_si128(reinterpret_cast<__m128i*>(dest_row + x), packed);
			}
			for (; x < w; ++x)
				dest_row[x] = src_row[2 * x + offset];
		} };

		// Y plane: every other byte of the YUY2 frame.
		auto* const __restrict y_plane{ check_plane(w, h, 0) };
		for (size_t y = 0; y < h; ++y)
			convert_row(src + y * 2 * w, y_plane + gsl::narrow<ptrdiff_t>(y) * stride, 0);

		// UV plane: the remaining bytes of the even rows, interleaved
		// U/V, which is exactly the odd bytes in order.
		auto* const __restrict uv_plane{ check_plane(w, h / 2, h) };
		for (size_t y = 0; y < h / 2; ++y)
			convert_row(src + 2 * y * 2 * w, uv_plane + gsl::narrow<ptrdiff_t>(y) * stride, 1);
	} else {
		copy_plane(pixels, 2 * w, h, 0);
	}

	// MSDN's a bald-faced liar and seriously values redundancy.
	unsigned long contiguous_length{};
	winrt::check_hresult(video_2d_buffer->GetContiguousLength(&contiguous_length));

	winrt::check_hresult(buffer.SetCurrentLength(contiguous_length));
}

auto write_sample(
	const OUTPUT_INFO& oip,
	IMFSinkWriter& sink_writer,
	int32_t f,
	const stream& stream,
	bool is_accelerated,
	mf_time time_stamp
) {
	if (oip.func_is_abort()) return false;

	oip.func_rest_time_disp(f, oip.n);

	auto buffer{ make_media_buffer(*stream.input_media_type, time_stamp) };

	const auto yuy2{ get_input_span(oip, f) };
	copy_frame(oip, *buffer, yuy2, is_accelerated);

	send_sample(
		sink_writer,
		{ stream.index, move(buffer), time_stamp * f, time_stamp }
	);

	return true;
}

auto copy_wave(IMFMediaBuffer& buffer, byte_span pcm) {
	unsigned char* buffer_begin{};
	unsigned long buffer_size{};

	// Despite Lock2DSize, the 3rd arg set null, but MSDN says it's OK.
	winrt::check_hresult(buffer.Lock(&buffer_begin, &buffer_size, nullptr));
	auto defer{ scope_exit([&] { buffer.Unlock(); }) };

	if (buffer_size < pcm.size())
		throw winrt::hresult_out_of_bounds{ L"Audio buffer is smaller than the sample" };

	const auto buffer_begin_not_null{ gsl::make_strict_not_null(buffer_begin) };
	const auto dest{ to_byte_span(buffer_begin_not_null, buffer_size) };

	ranges::copy(pcm, dest.begin());

	winrt::check_hresult(buffer.SetCurrentLength(gsl::narrow<unsigned long>(pcm.size())));
}

auto write_sample(
	const OUTPUT_INFO& oip,
	IMFSinkWriter& sink_writer,
	int32_t n,
	const stream& stream,
	bool report_progress
) {
	if (oip.func_is_abort()) return false;

	if (report_progress) oip.func_rest_time_disp(n, oip.audio_n);

	// One second of samples per request. func_get_audio counts samples,
	// not bytes.
	const auto max_samples{ oip.audio_rate };

	const auto audio_data{ get_input_span(oip, n, max_samples) };
	if (audio_data.empty()) return true;

	const auto actual_samples{ audio_data.size() / get_pcm_block_alignment(oip.audio_ch) };
	const mf_time sample_duration{ 10'000'000LL * gsl::narrow<int64_t>(actual_samples) / oip.audio_rate };
	const mf_time sample_time{ 10'000'000LL * n / oip.audio_rate };

	auto buffer{ make_media_buffer(
		*stream.input_media_type,
		sample_duration,
		gsl::narrow<uint32_t>(audio_data.size())
	) };

	copy_wave(*buffer, audio_data);

	send_sample(
		sink_writer,
		{ stream.index, move(buffer), sample_time, sample_duration }
	);

	return true;
}

bool output_session::write_video(const OUTPUT_INFO& oip, int32_t frame, bool is_accelerated) {
	return write_sample(oip, *sink_writer, frame, *streams.video, is_accelerated, video_duration);
}

bool output_session::write_audio(const OUTPUT_INFO& oip, int32_t sample, bool report_progress) {
	return write_sample(oip, *sink_writer, sample, *streams.audio, report_progress);
}

void output_session::end_video_segment() {
	winrt::check_hresult(sink_writer->NotifyEndOfSegment(streams.video->index));
}

void output_session::end_audio_segment() {
	winrt::check_hresult(sink_writer->NotifyEndOfSegment(streams.audio->index));
}

HRESULT output_session::finalize() {
	const auto hr{ sink_writer->Finalize() };
	finalized = true;
	return hr;
}

void output_session::abort(LOG_HANDLE& logger) noexcept {
	if (finalized) return;
	try {
		logger.info(&logger, L"Aborting...");
		const auto hr{ sink_writer->Finalize() };
		if (FAILED(hr)) {
			logger.error(&logger, format(L"Finalize failed. (0x{:08X})", bit_cast<uint32_t>(hr)).data());
		}
	} catch (...) {
		// Finalize runs from a scope guard; it must not throw.
	}
}

[[nodiscard("MFShutdown() couldn't be called.")]]
inline auto MFStartup(unsigned long flags = MFSTARTUP_FULL) {
	winrt::check_hresult(::MFStartup(MF_VERSION, flags));
	return unique_call<decltype(&::MFShutdown), ::MFShutdown>{};
}

auto check_info(const OUTPUT_INFO& oip) {
	if (not has_any_input(oip.flag))
		throw winrt::hresult_invalid_argument{ L"No input found" };

	const auto extension{ get_lower_extension(filesystem::path{ oip.savefile }) };

	if (is_audio_extension(extension) and not has_audio(oip.flag))
		throw winrt::hresult_invalid_argument{ L"You've just tried to output audio WITHOUT audio!" };
}

auto log_configuration(const configure::output_configuration& configuration, LOG_HANDLE& logger) {
	logger.info(&logger, format(
		L"MP4 video format: {}; Quality: {}; Audio bit rate: {}kbps; Acceleration: {}",
		configuration.is_hevc_preferable ? L"HEVC" : L"H.264",
		configuration.video_quality,
		(1 << 5) * (3 + configuration.audio_bit_rate),
		configuration.is_accelerated
	).data());
}


// Fast start by post-processing: move the moov box before mdat and
// shift the chunk offsets (stco/co64) by the size of moov. The sink
// writer cannot do this itself: MF_MPEG4SINK_MOOV_BEFORE_MDAT fails in
// Finalize with E_ACCESSDENIED, and MFTranscodeContainerType_FMPEG4
// produces fragmented MP4 instead of a regular fast-start MP4.

struct mp4_box {
	uint64_t offset{};
	uint64_t size{};
	array<char, 4> type{};
};

constexpr auto read_be32(span<const unsigned char, 4> p) {
	const auto value{ bit_cast<uint32_t>(array{ p[0], p[1], p[2], p[3] }) };
	if constexpr (endian::native == endian::big) {
		return value;
	} else {
		return byteswap(value);
	}
}

constexpr auto read_be64(span<const unsigned char, 8> p) {
	const auto value{ bit_cast<uint64_t>(array{ p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7] }) };
	if constexpr (endian::native == endian::big) {
		return value;
	} else {
		return byteswap(value);
	}
}

constexpr auto write_be32(span<unsigned char, 4> p, uint32_t value) {
	const auto swapped{ endian::native == endian::big ? value : byteswap(value) };
	const auto bytes{ bit_cast<array<unsigned char, 4>>(swapped) };
	ranges::copy(bytes, p.begin());
}

constexpr auto write_be64(span<unsigned char, 8> p, uint64_t value) {
	const auto swapped{ endian::native == endian::big ? value : byteswap(value) };
	const auto bytes{ bit_cast<array<unsigned char, 8>>(swapped) };
	ranges::copy(bytes, p.begin());
}

auto read_top_level_boxes(ifstream& input, uint64_t file_size) {
	vector<mp4_box> boxes;
	uint64_t offset{ 0 };
	while (offset + 8 <= file_size) {
		array<unsigned char, 16> header{};
		input.seekg(gsl::narrow<streamoff>(offset));
		input.read(reinterpret_cast<char*>(header.data()), 8);
		if (not input) break;

		uint64_t size{ read_be32(span{ header }.first<4>()) };
		auto header_size{ 8uz };
		if (size == 1) {
			input.read(reinterpret_cast<char*>(header.data() + 8), 8);
			if (not input) break;
			size = read_be64(span{ header }.subspan<8, 8>());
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

// Add delta to every stco/co64 entry in the moov box held in memory.
// Returns false if a 32-bit offset would overflow.
bool adjust_chunk_offsets(span<unsigned char> box, uint64_t delta) {
	static constexpr array container_types{
		array{ 'm', 'o', 'o', 'v' },
		array{ 't', 'r', 'a', 'k' },
		array{ 'm', 'd', 'i', 'a' },
		array{ 'm', 'i', 'n', 'f' },
		array{ 's', 't', 'b', 'l' }
	};

	size_t offset{ 0 };
	while (offset + 8 <= box.size()) {
		const auto size32{ read_be32(box.subspan(offset).first<4>()) };
		uint64_t size{ size32 };
		auto header_size{ 8uz };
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
		auto payload{ box.subspan(offset + header_size, gsl::narrow<size_t>(size) - header_size) };

		if (ranges::contains(container_types, type)) {
			if (not adjust_chunk_offsets(payload, delta)) return false;
		} else if (type == array{ 's', 't', 'c', 'o' } or type == array{ 'c', 'o', '6', '4' }) {
			const auto entry_size{ type[0] == 's' ? 4uz : 8uz };
			if (payload.size() < 8) return false;
			const auto entry_count{ read_be32(payload.subspan(4).first<4>()) };
			if (payload.size() < 8 + entry_count * entry_size) return false;
			for (auto i : views::iota(0u, entry_count)) {
				const auto entry{ payload.subspan(8 + i * entry_size, entry_size) };
				if (entry_size == 4) {
					const auto value{ static_cast<uint64_t>(read_be32(entry.first<4>())) + delta };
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

auto copy_range(ifstream& input, ofstream& output, uint64_t begin, uint64_t end) {
	vector<char> buffer(1024 * 1024);
	input.seekg(gsl::narrow<streamoff>(begin));
	auto remaining{ end - begin };
	while (remaining > 0) {
		const auto chunk{ remaining < buffer.size() ? remaining : static_cast<uint64_t>(buffer.size()) };
		input.read(buffer.data(), gsl::narrow<streamsize>(chunk));
		if (input.gcount() != gsl::narrow<streamsize>(chunk)) return false;
		output.write(buffer.data(), gsl::narrow<streamsize>(chunk));
		if (not output) return false;
		remaining -= chunk;
	}
	return true;
}

// Returns true when the file is fast-start afterwards (or already was).
// On failure the original file is left untouched.
auto relocate_moov_before_mdat(const filesystem::path& path) {
	ifstream input{ path, ios::binary };
	if (not input) return false;

	const auto file_size{ filesystem::file_size(path) };
	const auto boxes{ read_top_level_boxes(input, file_size) };

	const auto find_box{ [&](array<char, 4> type) -> optional<mp4_box> {
		const auto it{ ranges::find(boxes, type, &mp4_box::type) };
		return it == boxes.end() ? nullopt : optional{ *it };
	} };
	const auto moov{ find_box(array{ 'm', 'o', 'o', 'v' }) };
	const auto mdat{ find_box(array{ 'm', 'd', 'a', 't' }) };
	if (not moov.has_value() or not mdat.has_value()) return false;
	if (moov->offset < mdat->offset) return true;

	// Read moov and shift its chunk offsets by its own size: everything
	// from mdat onwards moves that far when moov is inserted before it.
	vector<unsigned char> moov_data(gsl::narrow<size_t>(moov->size));
	input.seekg(gsl::narrow<streamoff>(moov->offset));
	input.read(reinterpret_cast<char*>(moov_data.data()), gsl::narrow<streamsize>(moov_data.size()));
	if (not input) return false;
	if (not adjust_chunk_offsets(moov_data, moov->size)) return false;

	auto temp_path{ path };
	temp_path += L".faststart.tmp";
	{
		ofstream output{ temp_path, ios::binary | ios::trunc };
		if (not output) return false;
		const auto ok{
			copy_range(input, output, 0, mdat->offset)
			and [&] {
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
	auto backup_path{ path };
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

bool output_file(
	const OUTPUT_INFO& oip,
	const configure::output_configuration& configuration,
	LOG_HANDLE& logger
) noexcept {
	// Nothing may throw out of here: the caller is a noexcept plugin entry
	// point, and an escaping exception terminates AviUtl2 instead of
	// reporting a failed output.
	try {
		check_info(oip);

		auto com_cleanup{ CoInitializeEx() };
		auto mf_cleanup{ MFStartup() };

		auto session{ make_initialized_sink_writer(oip, configuration, logger) };
		auto deferred_finalize{ scope_exit([&] { session.abort(logger); }) };

		log_configuration(configuration, logger);

		oip.func_set_buffer_size(8, 8);

		if (session.streams.video.has_value()) {
			session.video_duration = get_average_time_per_frame(*session.streams.video->input_media_type);
			logger.info(&logger, L"Video stream found.");
		}
		if (session.streams.audio.has_value())
			logger.info(&logger, L"Audio stream found.");

		// Interleave by timestamp. Sending all video and then all audio
		// forces the muxer to buffer one stream while waiting for the other.
		auto frame{ 0 };
		auto sample{ 0 };
		auto video_ended{ false };
		auto audio_ended{ false };
		while ((session.streams.video.has_value() and frame < oip.n)
			or (session.streams.audio.has_value() and sample < oip.audio_n)) {
			if (session.streams.video.has_value() and frame >= oip.n and not video_ended) {
				session.end_video_segment();
				video_ended = true;
			}
			if (session.streams.audio.has_value() and sample >= oip.audio_n and not audio_ended) {
				session.end_audio_segment();
				audio_ended = true;
			}

			const auto take_video{ [&] {
				if (not session.streams.audio.has_value() or sample >= oip.audio_n) return true;
				if (not session.streams.video.has_value() or frame >= oip.n) return false;
				const auto video_time{ session.video_duration * frame };
				const mf_time audio_time{ 10'000'000LL * sample / oip.audio_rate };
				return video_time <= audio_time;
			}() };

			if (take_video and session.streams.video.has_value()) {
				if (not session.write_video(oip, frame, configuration.is_accelerated))
					return false;
				++frame;
			} else if (session.streams.audio.has_value()) {
				if (not session.write_audio(oip, sample, not session.streams.video.has_value()))
					return false;
				sample += oip.audio_rate;
			}
		}

		logger.info(&logger, L"Finalizing. It may take a while...");
		const auto finalize_hr{ session.finalize() };
		if (FAILED(finalize_hr)) {
			logger.error(&logger, format(L"Finalize failed. (0x{:08X})", bit_cast<uint32_t>(finalize_hr)).data());
			return false;
		}

		const auto extension{ get_lower_extension(filesystem::path{ oip.savefile }) };
		if (extension == ".mp4" or extension == ".m4a") {
			auto relocated{ false };
			try {
				relocated = relocate_moov_before_mdat(filesystem::path{ oip.savefile });
			} catch (...) {
				relocated = false;
			}
			if (relocated) {
				logger.info(&logger, L"Moved moov before mdat for fast start.");
			} else {
				// The file itself is complete; it just is not fast-start.
				logger.warn(&logger, L"Could not move moov before mdat; the file is not fast-start.");
			}
		}
		return true;
	} catch (const winrt::hresult_error& failed) {
		try {
			logger.error(&logger, format(
				L"{} (0x{:08X})",
				failed.message().data(),
				bit_cast<uint32_t>(failed.code().value)
			).data());
		} catch (...) {}
		return false;
	} catch (const std::exception& failed) {
		try {
			logger.error(&logger, winrt::to_hstring(failed.what()).c_str());
		} catch (...) {}
		return false;
	} catch (...) {
		logger.error(&logger, L"An unexpected error occurred.");
		return false;
	}
}

}
