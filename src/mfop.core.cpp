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

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <codecapi.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wmcodecdsp.h>

#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>

#define WINRT_LEAN_AND_MEAN
#include <winrt/base.h>

#include "aviutl2_sdk/logger2.h"
#include "aviutl2_sdk/output2.h"

#pragma warning(push)
#pragma warning(disable: ALL_CPPCORECHECK_WARNINGS)
#pragma warning(disable: 26433 26434 26456 28182)
#include <wil/com.h>
#include <wil/stl.h>
#pragma warning(pop)

#include <chrono>
#include <ranges>

#pragma comment(lib, "Mfplat")
#pragma comment(lib, "Mfreadwrite")
#pragma comment(lib, "Mfuuid")
#pragma comment(lib, "d3d11")

#define UNEXPECT_IF_FAILED(hr) do { \
	const auto __mfop_hr{ wil::verify_hresult(hr) }; \
	if (FAILED(__mfop_hr)) [[unlikely]] return std::unexpected{ mfop::error{ make_hresult_error_code(__mfop_hr), #hr } }; \
} while (0)

#define RETURN_IF_UNEXPECTED(__mfop_expected) do { \
	if (not __mfop_expected) [[unlikely]] return std::unexpected{ __mfop_expected.error() }; \
} while (0)

module mfop;

import :core;

import std;

using namespace std;
using namespace std::chrono;
using namespace std::literals;

using namespace wil;

static LOG_HANDLE* aviutl_logger;

namespace mfop {
constexpr auto audio_bits_per_sample{ 16 };

constexpr auto null_stream_index{ -1 };

using nv12_t = vector<std::byte>;
using uint32_pair = pair<uint32_t, uint32_t>;
using resolution_t = uint32_pair;
using fps_t = uint32_pair;
using writable_byte_span = gsl::span<std::byte>;
using byte_span = gsl::span<const std::byte>;
using stream_indices_t = pair<uint32_t, uint32_t>;
using IMFMediaTypes = pair<com_ptr_nothrow<IMFMediaType>, com_ptr_nothrow<IMFMediaType>>;
using sink_writer_with_indices_and_media_types_t = tuple<com_ptr_nothrow<IMFSinkWriter>, stream_indices_t, IMFMediaTypes>;
template<typename T> using result = expected<T, error>;

//struct alignas(64) session_data {
//	OUTPUT_INFO* oip;
//	configure::output_configuration* configuration;
//	LOG_HANDLE* aviutl_logger;
//	uint32_t video_index;
//	com_ptr_nothrow<IMFSinkWriter> sink_writer;
//	com_ptr_nothrow<IMFMediaTypes> video_type, audio_type;
//	uint32_t audio_index;
//};

struct alignas(32) stream_data {
	uint32_t id;
	com_ptr_nothrow<IMFMediaType> input_media_type;
	uint32_t index;
	com_ptr_nothrow<IMFMediaType> output_media_type;
};

struct sample_buffer {
	uint32_t index;
	com_ptr_nothrow<IMFMediaBuffer> buffer;
	nanoseconds time, duration;
};

constexpr auto convert_to_nv12(
	byte_span yuy2,
	size_t yuy2_stride
) {
	static constexpr auto take_y{ views::stride(2) };
	static constexpr auto take_necessary_uv{ [](size_t yuy2_stride) noexcept {
		return views::chunk(yuy2_stride)
			| views::stride(2)
			| views::join
			| views::drop(1)
			| views::stride(2);
	} };

	const auto image_size{ yuy2.size() / 2 };

	nv12_t nv12;
	nv12.reserve(image_size * 3 / 2);

	nv12.append_range(yuy2 | take_y);
	nv12.append_range(yuy2 | take_necessary_uv(yuy2_stride));

	return nv12;
}

auto make_hresult_error_code(HRESULT hr) noexcept {
	wil::verify_hresult(hr);
	return error_code{ gsl::narrow_cast<int>(hr), system_category() };
}

constexpr auto has_video(integral auto flag) noexcept {
	return cmp_not_equal(flag bitand OUTPUT_INFO::FLAG_VIDEO, 0);
}

constexpr auto has_audio(integral auto flag) noexcept {
	return cmp_not_equal(flag bitand OUTPUT_INFO::FLAG_AUDIO, 0);
}

constexpr auto has_any_input(integral auto flag) noexcept {
	return has_video(flag) or has_audio(flag);
}

constexpr auto is_audio_extension(const filesystem::path& extension) noexcept {
	return extension == ".wma" or extension == ".m4a";
}

constexpr auto get_fourcc(winrt::guid video_format) noexcept {
	return video_format.Data1;
}

constexpr auto get_pcm_block_alignment(
	uint32_t audio_ch,
	uint32_t bit = audio_bits_per_sample
) noexcept {
	return (audio_ch * bit) / 8;
}

constexpr auto get_suitable_input_video_format(bool is_accelerated) noexcept {
	return is_accelerated ? MFVideoFormat_NV12 : MFVideoFormat_YUY2;
}

auto get_resolution(IMFMediaType& media_type) noexcept {
	resolution_t resolution{};
	MFGetAttributeSize(&media_type, MF_MT_FRAME_SIZE, &resolution.first, &resolution.second);
	return resolution;
}

auto get_fps(IMFMediaType& media_type) noexcept {
	fps_t fps{};
	MFGetAttributeRatio(&media_type, MF_MT_FRAME_RATE, &fps.first, &fps.second);
	return fps;
}

auto get_average_time_per_frame(IMFMediaType& media_type) noexcept {
	const auto [rate, scale] { get_fps(media_type) };

	uint64_t result{};
	MFFrameRateToAverageTimePerFrame(rate, scale, &result);

	return nanoseconds{ result };
}

constexpr auto get_suitable_output_video_format_guid(
	const filesystem::path& extension,
	bool is_hevc_preferable
) noexcept {
	if (extension == ".mp4") [[likely]] return is_hevc_preferable ? MFVideoFormat_HEVC : MFVideoFormat_H264;
	if (extension == ".wmv") return MFVideoFormat_WVC1;
	return MFVideoFormat_H264;
}

writable_byte_span to_byte_span(gsl::strict_not_null<void*> begin, size_t size) {
	auto ptr{ start_lifetime_as_array<std::byte>(begin, size) };
	return { assume_aligned<32>(ptr), size };
}

byte_span get_input_span(const OUTPUT_INFO& oip, int32_t frame) {
	auto ptr{ oip.func_get_video(frame, FCC('YUY2')) };
	const auto size{ 2uz * oip.w * oip.h };
	const gsl::strict_not_null ptr_not_null{ ptr };
	return to_byte_span(ptr_not_null, size);
}

byte_span get_input_span(const OUTPUT_INFO& oip, int32_t n, int32_t max_samples) {
	int32_t actual_samples{};
	auto ptr{ oip.func_get_audio(n, max_samples, &actual_samples, WAVE_FORMAT_PCM) };
	if (actual_samples <= 0) return {};

	const gsl::strict_not_null ptr_not_null{ ptr };
	const auto size{ gsl::narrow_cast<size_t>(actual_samples) };

	return to_byte_span(ptr_not_null, size);
}

auto make_d3d11_device() {
	com_ptr_nothrow<ID3D11Device> temp{};

	static constexpr array d3d_feature_levels{
		D3D_FEATURE_LEVEL_11_1,
		D3D_FEATURE_LEVEL_11_0,
		D3D_FEATURE_LEVEL_10_1,
		D3D_FEATURE_LEVEL_10_0,
		D3D_FEATURE_LEVEL_9_3,
		D3D_FEATURE_LEVEL_9_2,
		D3D_FEATURE_LEVEL_9_1
	};

	D3D11CreateDevice(
		nullptr,
		D3D_DRIVER_TYPE_HARDWARE,
		nullptr,
		D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
		d3d_feature_levels.data(),
		gsl::narrow_cast<uint32_t>(d3d_feature_levels.size()),
		D3D11_SDK_VERSION,
		out_ptr(temp),
		nullptr,
		nullptr
	);

	return temp;
}

auto make_dxgi_device_manager() {
	aviutl_logger->info(aviutl_logger, L"Preparing DirectX Video Acceleration...");

	com_ptr_nothrow<IMFDXGIDeviceManager> dxgi_device_manager{};

	uint32_t reset_token{};
	const auto directx_device{ make_d3d11_device() };
	MFCreateDXGIDeviceManager(&reset_token, out_ptr(dxgi_device_manager));
	dxgi_device_manager->ResetDevice(directx_device.get(), reset_token);

	return dxgi_device_manager;
}

auto enable_mp4_fast_start(IMFAttributes& attr) {
	attr.SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_FMPEG4);
	attr.SetUINT32(MF_MPEG4SINK_MOOV_BEFORE_MDAT, true);
}

auto enable_acceleration(IMFAttributes& attr) {
	const auto d3d_manager{ make_dxgi_device_manager() };
	attr.SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, true);
	attr.SetUnknown(MF_SINK_WRITER_D3D_MANAGER, d3d_manager.get());
}

auto make_media_type() {
	com_ptr_nothrow<IMFMediaType> media_type{};
	MFCreateMediaType(out_ptr(media_type));
	return media_type;
}

auto enable_vc1_qvba(IMFAttributes& attributes, uint32_t quality) {
	attributes.SetUINT32(MFPKEY_VBRENABLED.fmtid, true);
	attributes.SetUINT32(MFPKEY_CONSTRAIN_ENUMERATED_VBRQUALITY.fmtid, true);
	attributes.SetUINT32(MFPKEY_DESIRED_VBRQUALITY.fmtid, quality);
}

auto set_color_space_media_types(IMFMediaType& media_type, size_t height) {
	media_type.SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);

	static constexpr auto is_4k{ [](size_t h) { return h >= 2160; } };
	static constexpr auto is_sd{ [](size_t h) { return h <= 720; } };

	if (is_sd(height)) [[unlikely]] {
		aviutl_logger->info(aviutl_logger, L"Color space desires BT.601.");
		media_type.SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_SMPTE170M);
		media_type.SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
		media_type.SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
	} else if (is_4k(height)) {
		aviutl_logger->info(aviutl_logger, L"Color space desires BT.2020 (12bit).");
		media_type.SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT2020);
		media_type.SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT2020_12);
		media_type.SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_2020);
	} else {
		aviutl_logger->info(aviutl_logger, L"Color space desires BT.709.");
		media_type.SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
		media_type.SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
		media_type.SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
	}
}

auto make_input_media_type(resolution_t resolution, fps_t fps, bool is_accelerated) {
	auto input_video_media_type{ make_media_type() };

	const auto [width, height] { resolution };
	const auto [rate, scale] { fps };
	input_video_media_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
	input_video_media_type->SetGUID(MF_MT_SUBTYPE, get_suitable_input_video_format(is_accelerated));
	input_video_media_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
	input_video_media_type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, true);
	MFSetAttributeSize(input_video_media_type.get(), MF_MT_FRAME_SIZE, width, height);
	MFSetAttributeRatio(input_video_media_type.get(), MF_MT_FRAME_RATE, rate, scale);
	MFSetAttributeRatio(input_video_media_type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

	return input_video_media_type;
}

auto make_input_media_type(uint32_t channel_count, uint32_t sampling_rate, bool is_asf) {
	auto input_audio_media_type{ make_media_type() };

	input_audio_media_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
	input_audio_media_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
	input_audio_media_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, audio_bits_per_sample);
	input_audio_media_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sampling_rate);
	input_audio_media_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channel_count);
	input_audio_media_type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, true);

	if (is_asf) {
		const auto block_alignment{ get_pcm_block_alignment(channel_count) };
		input_audio_media_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, block_alignment);
		input_audio_media_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, block_alignment * sampling_rate);
		input_audio_media_type->SetUINT32(MF_MT_AVG_BITRATE, sampling_rate * audio_bits_per_sample * channel_count);
	}

	return input_audio_media_type;
}

auto make_input_media_types(
	const OUTPUT_INFO& oip,
	winrt::guid output_video_format = {},
	bool is_accelerated = false
) {
	const auto is_asf{ get_fourcc(output_video_format) == FCC('WVC1') };

	static constexpr auto make_null_media_type{ [] { return make_media_type(); } };

	auto video_media_type{ [&] {
		if (has_video(oip.flag) and not (output_video_format == winrt::guid{}))
			return make_input_media_type({ oip.w, oip.h },{ oip.rate, oip.scale }, is_accelerated);
		else
			return make_null_media_type();
	}() };

	auto audio_media_type{ [&] {
		if (has_audio(oip.flag))
			return make_input_media_type(oip.audio_ch, oip.audio_rate, is_asf);
		else
			return make_null_media_type();
	}() };

	IMFMediaTypes result{ move(video_media_type), move(audio_media_type) };

	return result;
}

result<error_code> send_sample(IMFSinkWriter& sink_writer, const sample_buffer& data) {
	const auto sample{ [&] {
		com_ptr_nothrow<IMFSample> temp{};
		MFCreateSample(out_ptr(temp));
		temp->AddBuffer(data.buffer.get());
		temp->SetSampleTime(data.time.count());
		temp->SetSampleDuration(data.duration.count());
		return temp;
	}() };

	UNEXPECT_IF_FAILED(sink_writer.WriteSample(data.index, sample.get()));

	return make_hresult_error_code(S_OK);
}

class sink_writer_callbacks final: public winrt::implements<sink_writer_callbacks, IMFSinkWriterCallback> {
public:
	HRESULT OnFinalize(HRESULT hr) noexcept override {
		if (SUCCEEDED(hr))
			aviutl_logger->info(aviutl_logger, L"Output completed successfully.");
		else
			aviutl_logger->warn(aviutl_logger, L"Attention, the output file may be CORRUPTED.");

		return hr;
	}
};

result<com_ptr_nothrow<IMFSinkWriter>> make_sink_writer(
	zwstring_view output_name,
	bool is_accelerated,
	const winrt::guid& output_video_format
) {
	const auto sink_writer_attributes{ [&] {
		com_ptr_nothrow<IMFAttributes> temp{};
		MFCreateAttributes(out_ptr(temp), 4);

		temp->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, true);

		if (get_fourcc(output_video_format) == FCC('H264'))
			[[likely]] enable_mp4_fast_start(*temp);

		if (is_accelerated)
			enable_acceleration(*temp);

		com_ptr_nothrow<sink_writer_callbacks> callbacks{};
		temp->SetUnknown(MF_SINK_WRITER_ASYNC_CALLBACK, callbacks.get());

		return temp;
	}() };

	com_ptr_nothrow<IMFSinkWriter> sink_writer{};
	UNEXPECT_IF_FAILED(
		MFCreateSinkWriterFromURL(
			str_raw_ptr(output_name),
			nullptr,
			sink_writer_attributes.get(),
			out_ptr(sink_writer)
		)
	);

	return sink_writer;
}

auto make_output_media_type(IMFMediaType& input_media_type, const winrt::guid& output_video_format) {
	const auto [width, height] { get_resolution(input_media_type) };
	const auto [rate, scale] { get_fps(input_media_type) };

	const auto temp{ make_media_type() };
	temp->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
	temp->SetGUID(MF_MT_SUBTYPE, output_video_format);
	MFSetAttributeSize(temp.get(), MF_MT_FRAME_SIZE, width, height);
	MFSetAttributeRatio(temp.get(), MF_MT_FRAME_RATE, rate, scale);
	temp->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
	set_color_space_media_types(*temp, height);

	switch (get_fourcc(output_video_format)) {
	[[likely]] case FCC('H264'):
		temp->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
		break;
	case FCC('HEVC'):
		temp->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8);
		temp->SetUINT32(MF_MT_MPEG2_LEVEL, eAVEncH265VLevel5_1);
		[[fallthrough]];
	default:
		// This key is always ignored, but necessary.
		temp->SetUINT32(MF_MT_AVG_BITRATE, 12000000);
		break;
	}

	return temp;
}

result<uint32_t> configure_output(
	IMFSinkWriter& sink_writer,
	IMFMediaType& input_media_type,
	const winrt::guid& output_video_format
) {
	const auto output_video_media_type{ make_output_media_type(input_media_type, output_video_format) };

	unsigned long video_index{};
	UNEXPECT_IF_FAILED(sink_writer.AddStream(output_video_media_type.get(), &video_index));

	return video_index;
}

auto make_output_media_type(
	IMFMediaType& input_media_type,
	integral auto output_bit_rate,
	const winrt::guid& output_video_format
) {
	const auto temp{ make_media_type() };

	temp->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
	temp->SetGUID(MF_MT_SUBTYPE, get_fourcc(output_video_format) == FCC('WVC1') ? MFAudioFormat_WMAudioV9 : MFAudioFormat_AAC);
	temp->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, MFGetAttributeUINT32(&input_media_type, MF_MT_AUDIO_NUM_CHANNELS, 2));
	temp->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, (3 + output_bit_rate) * 4000);
	temp->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, MFGetAttributeUINT32(&input_media_type, MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000));
	temp->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, audio_bits_per_sample);

	return temp;
}

result<uint32_t> configure_output(
	IMFSinkWriter& sink_writer,
	IMFMediaType& input_media_type,
	integral auto output_bit_rate,
	const winrt::guid& output_video_format
) {
	const auto output_audio_media_type{ make_output_media_type(input_media_type, output_bit_rate, output_video_format) };

	unsigned long audio_index{};
	UNEXPECT_IF_FAILED(sink_writer.AddStream(output_audio_media_type.get(), &audio_index));

	return audio_index;
}

result<unsigned long> configure_video_input(
	IMFSinkWriter& sink_writer,
	unsigned long index,
	uint32_t quality,
	const winrt::guid& output_video_format,
	IMFMediaType& input_video_media_type
) {
	com_ptr_nothrow<IMFAttributes> encoder_attributes{};
	MFCreateAttributes(out_ptr(encoder_attributes), 5);

	switch (get_fourcc(output_video_format)) {
	default:
	[[likely]] case FCC('H264'):
		encoder_attributes->SetUINT32(CODECAPI_AVEncH264CABACEnable, true);
		[[fallthrough]];
	case FCC('HEVC'):
		encoder_attributes->SetUINT32(CODECAPI_AVEncMPVDefaultBPictureCount, 2);
		encoder_attributes->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_Quality);
		encoder_attributes->SetUINT32(CODECAPI_AVEncCommonQuality, quality);
		encoder_attributes->SetUINT32(CODECAPI_AVEncNumWorkerThreads, 0);
		encoder_attributes->SetUINT32(CODECAPI_AVLowLatencyMode, false);
		break;
	case FCC('WVC1'):
		encoder_attributes->SetUINT32(MFPKEY_COMPRESSIONOPTIMIZATIONTYPE.fmtid, 1);
		enable_vc1_qvba(*encoder_attributes, quality);
		break;
	}

	UNEXPECT_IF_FAILED(sink_writer.SetInputMediaType(index, &input_video_media_type, encoder_attributes.get()));

	return index;
}

result<uint32_t> configure_audio_input(
	IMFSinkWriter& sink_writer,
	uint32_t index,
	uint32_t quality,
	const winrt::guid& output_video_format,
	IMFMediaType& input_audio_media_type
) {
	com_ptr_nothrow<IMFAttributes> encoder_attributes{};

	if (get_fourcc(output_video_format) == FCC('WVC1')) {
		MFCreateAttributes(out_ptr(encoder_attributes), 3);
		enable_vc1_qvba(*encoder_attributes, quality);
	}

	UNEXPECT_IF_FAILED(sink_writer.SetInputMediaType(index, &input_audio_media_type, encoder_attributes.get()));

	return index;
}

result<uint32_t> configure_stream(
	IMFSinkWriter& sink_writer,
	uint32_t quality,
	IMFMediaType& input_media_type,
	const winrt::guid& output_video_format
) {
	return configure_output(sink_writer, input_media_type, output_video_format)
		.and_then([&](auto&& i) { return configure_video_input(sink_writer, i, quality, output_video_format, input_media_type); });
}

result<uint32_t> configure_stream(
	IMFSinkWriter& sink_writer,
	integral auto output_bit_rate,
	uint32_t quality,
	IMFMediaType& input_media_type,
	const winrt::guid& output_video_format
) {
	return configure_output(sink_writer, input_media_type, output_bit_rate, output_video_format)
		.and_then([&](auto&& i) { return configure_audio_input(sink_writer, i, quality, output_video_format, input_media_type); });
}

result<stream_indices_t> configure_streams(
	IMFSinkWriter& sink_writer,
	uint32_t quality,
	integral auto output_bit_rate,
	const IMFMediaTypes& input_media_types,
	const winrt::guid& output_video_format
) noexcept {
	result<uint32_t> video_index{ [&] {
		return input_media_types.first
			? configure_stream(sink_writer, quality, *input_media_types.first, output_video_format)
			: null_stream_index;
	}() };
	RETURN_IF_UNEXPECTED(video_index);

	result<uint32_t> audio_index{ [&] {
		return input_media_types.second
			? configure_stream(sink_writer, output_bit_rate, quality, *input_media_types.second, output_video_format)
			: null_stream_index;
	}() };
	RETURN_IF_UNEXPECTED(audio_index);

	stream_indices_t result{ *video_index, *audio_index };

	return result;
}

result<sink_writer_with_indices_and_media_types_t> make_initialized_sink_writer(
	const OUTPUT_INFO& oip,
	const configure::output_configuration& configuration
) {
	winrt::guid output_video_format{};

	const auto extension{ filesystem::path{ oip.savefile }.extension() };

	if (has_video(oip.flag) and not is_audio_extension(extension))
		output_video_format = get_suitable_output_video_format_guid(extension, configuration.is_hevc_preferable);

	auto media_types{ make_input_media_types(oip, output_video_format, configuration.is_accelerated) };

	auto sink_writer{ make_sink_writer(oip.savefile, configuration.is_accelerated, output_video_format) };
	RETURN_IF_UNEXPECTED(sink_writer);

	auto indices{ configure_streams(**sink_writer, configuration.video_quality, configuration.audio_bit_rate, media_types, output_video_format) };
	RETURN_IF_UNEXPECTED(indices);

	UNEXPECT_IF_FAILED((*sink_writer)->BeginWriting());

	sink_writer_with_indices_and_media_types_t result{ move(*sink_writer), move(*indices), move(media_types) };

	return result;
}

auto make_media_buffer(
	IMFMediaType& input_media_type,
	nanoseconds time_stamp,
	uint32_t minimal_length = 0,
	uint32_t minimal_alignment = 32
) {
	com_ptr_nothrow<IMFMediaBuffer> temp{};
	MFCreateMediaBufferFromMediaType(
		&input_media_type,
		time_stamp.count(),
		minimal_length,
		minimal_alignment,
		out_ptr(temp)
	);
	return temp;
}

auto copy_frame(IMFMediaBuffer& buffer, byte_span pixels) {
	com_ptr_nothrow<IMF2DBuffer2> video_2d_buffer{};
	com_query_to_nothrow(&buffer, &video_2d_buffer);

	uint8_t* scanline{};
	uint8_t* buffer_begin{};
	long stride{};
	unsigned long buffer_size{};

	video_2d_buffer->Lock2DSize(MF2DBuffer_LockFlags_Write, &scanline, &stride, &buffer_begin, &buffer_size);
	auto defer{ scope_exit([&] { video_2d_buffer->Unlock2D(); }) };

	const gsl::strict_not_null buffer_begin_not_null{ buffer_begin };
	const auto dest{ to_byte_span(buffer_begin_not_null, buffer_size) };

	ranges::copy(pixels, dest.begin());

	// MSDN's a bald-faced liar and seriously values redundancy.
	unsigned long contiguous_length{};
	video_2d_buffer->GetContiguousLength(&contiguous_length);

	buffer.SetCurrentLength(contiguous_length);
}

result<error_code> write_sample(
	const OUTPUT_INFO& oip,
	IMFSinkWriter& sink_writer,
	int32_t f,
	uint32_t index,
	IMFMediaType& input_media_type,
	bool is_accelerated,
	nanoseconds time_stamp
) {
	if (oip.func_is_abort())
		return unexpected{ error{ make_hresult_error_code(E_ABORT), "the video processing" } };

	oip.func_rest_time_disp(f, oip.n);

	auto buffer{ make_media_buffer(input_media_type, time_stamp) };

	const auto yuy2{ get_input_span(oip, f) };
	if (is_accelerated) {
		const auto nv12{ convert_to_nv12(yuy2, 2uz * oip.w) };
		copy_frame(*buffer, nv12);
	} else {
		copy_frame(*buffer, yuy2);
	}

	return send_sample(
		sink_writer,
		{ index, move(buffer), time_stamp * f, time_stamp }
	);
}

auto copy_wave(IMFMediaBuffer& buffer, byte_span pcm) {
	uint8_t* buffer_begin{};
	unsigned long buffer_size{};

	// Despite Lock2DSize, the 3rd arg set null, but MSDN says it's OK.
	buffer.Lock(&buffer_begin, &buffer_size, nullptr);
	auto defer{ scope_exit([&] { buffer.Unlock(); }) };

	const auto dest{ to_byte_span(gsl::strict_not_null{ buffer_begin }, buffer_size) };

	ranges::copy(pcm, dest.begin());

	buffer.SetCurrentLength(gsl::narrow_cast<unsigned long>(pcm.size()));
}

result<error_code> write_sample(
	const OUTPUT_INFO& oip,
	IMFSinkWriter& sink_writer,
	int32_t n,
	uint32_t index,
	IMFMediaType& input_media_type
) {
	if (oip.func_is_abort())
		return unexpected{ error{ make_hresult_error_code(E_ABORT), "the audio processing" } };

	oip.func_rest_time_disp(n, oip.audio_n);

	const auto max_samples{ get_pcm_block_alignment(oip.audio_ch) * oip.audio_rate };

	const auto audio_data{ get_input_span(oip, n, max_samples) };
	if (audio_data.empty())
		return make_hresult_error_code(S_FALSE);
	if (not in_range<uint32_t>(audio_data.size()))
		return make_hresult_error_code(E_OUTOFMEMORY);

	static constexpr signed_integral auto a{ duration_cast<nanoseconds>(0.01s).count() };

	const nanoseconds sample_duration{ a * audio_data.size() / max_samples };
	const nanoseconds sample_time{ a * n / oip.audio_rate };

	auto buffer{ make_media_buffer(
		input_media_type,
		sample_time,
		gsl::narrow_cast<uint32_t>(audio_data.size())
	) };

	copy_wave(*buffer, audio_data);

	return send_sample(
		sink_writer,
		{ index, move(buffer), sample_time, sample_duration }
	);
}

[[nodiscard("MFShutdown() couldn't be called.")]]
inline auto MFStartup(unsigned long flags = MFSTARTUP_FULL) noexcept {
	FAIL_FAST_IF_FAILED(::MFStartup(MF_VERSION, flags));
	return unique_call<decltype(&::MFShutdown), ::MFShutdown>{};
}

result<bool> check_info(const OUTPUT_INFO& oip) {
	if (not has_any_input(oip.flag))
		[[unlikely]] return unexpected{ error{ make_hresult_error_code(E_INVALIDARG), "this session: no input found" } };

	const auto extension{ filesystem::path{ oip.savefile }.extension() };

	if (is_audio_extension(extension) and not has_audio(oip.flag))
		[[unlikely]] return unexpected{ error{ make_hresult_error_code(E_INVALIDARG), "this session: you've just tried to output audio WITHOUT audio" } };

	return true;
}

result<error_code> output_file(
	const OUTPUT_INFO& oip,
	const configure::output_configuration& configuration,
	LOG_HANDLE& logger
) {
	RETURN_IF_UNEXPECTED(check_info(oip));

	auto com_cleanup{ CoInitializeEx_failfast() };
	auto mf_cleanup{ MFStartup() };

	aviutl_logger = &logger;

	auto sink_writer_with_indices{ make_initialized_sink_writer(oip, configuration) };
	RETURN_IF_UNEXPECTED(sink_writer_with_indices);

	const auto [sink_writer, indices, input_media_types] { *sink_writer_with_indices };
	auto defer_sink_writer{ scope_exit([&] { sink_writer->Finalize(); }) };

	aviutl_logger->info(aviutl_logger, format(
		L"MP4 video format: {}; Quality: {}; Audio bit rate: {}kbps; Acceleration: {}",
		configuration.is_hevc_preferable ? L"HEVC" : L"H.264",
		configuration.video_quality,
		(1 << 5) * (3 + configuration.audio_bit_rate),
		configuration.is_accelerated
	).data());

	oip.func_set_buffer_size(8, 8);

	auto defer_abortion{ scope_exit([&] {
		aviutl_logger->info(aviutl_logger, L"Aborting...");
	}) };

	if (input_media_types.first) [[likely]] {
		aviutl_logger->info(aviutl_logger, L"Video stream found; sending samples to the writer...");

		const auto video_time_stamp{ get_average_time_per_frame(*input_media_types.first) };

		for (auto f : views::iota(0, oip.n))
			RETURN_IF_UNEXPECTED(write_sample(oip, *sink_writer, f, indices.first, *input_media_types.first, configuration.is_accelerated, video_time_stamp));
	}

	if (input_media_types.second) {
		aviutl_logger->info(aviutl_logger, L"Audio stream found; sending samples to the writer...");

		for (auto n{ 0 }; n < oip.audio_n; n += oip.audio_rate)
			RETURN_IF_UNEXPECTED(write_sample(oip, *sink_writer, n, indices.second, *input_media_types.second));
	}

	defer_abortion.release();
	aviutl_logger->info(aviutl_logger, L"Finalizing. It may take a while...");

	return make_hresult_error_code(S_OK);
}
}
