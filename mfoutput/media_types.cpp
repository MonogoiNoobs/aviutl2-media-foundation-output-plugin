/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Implementation of the mfoutput.media_types module.
 */

module;

#include <codecapi.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wmcodecdsp.h>

#include <gsl/narrow>

#include <aviutl2_sdk/logger2.h>

#include <wil/com.h>
#include <wil/resource.h>
#include <wil/result_macros.h>
#include <wil/stl.h>

#include <winrt/base.h>

#pragma comment(lib, "Mfplat")
#pragma comment(lib, "Mfreadwrite")
#pragma comment(lib, "Mfuuid")
#pragma comment(lib, "windowsapp")

module mfoutput.media_types;

import std;

namespace mfoutput::media_types {

constexpr std::uint32_t audio_bits_per_sample{16};

/** \brief Nominal video bit rate handed to the encoder, in bits per
 * second. Under quality-based VBR the encoder ignores this value
 * completely; it carries no meaning, but some value must be set, so
 * the current one is arbitrary. */
constexpr std::uint32_t nominal_video_bit_rate{12'000'000};

/** \brief Bits per byte, for converting kbps to bytes per second. */
constexpr std::uint32_t bits_per_byte{8};

namespace {

/**
 * \brief Extracts the FourCC from a Media Foundation video format GUID.
 */
constexpr std::uint32_t get_fourcc(const winrt::guid &video_format) noexcept { return video_format.Data1; }

/**
 * \brief Input pixel format: NV12 for the hardware path, YUY2 otherwise.
 */
constexpr winrt::guid get_suitable_input_video_format(acceleration acceleration_mode) noexcept {
	return acceleration_mode == acceleration::hardware ? MFVideoFormat_NV12 : MFVideoFormat_YUY2;
}

/**
 * \brief Reads the frame size from a video media type.
 */
video_resolution get_resolution(IMFMediaType &media_type) {
	video_resolution result{};
	THROW_IF_FAILED(MFGetAttributeSize(&media_type, MF_MT_FRAME_SIZE, &result.width, &result.height));
	return result;
}

/**
 * \brief Reads the frame rate from a video media type.
 */
frame_rate get_fps(IMFMediaType &media_type) {
	frame_rate result{};
	THROW_IF_FAILED(MFGetAttributeRatio(&media_type, MF_MT_FRAME_RATE, &result.rate, &result.scale));
	return result;
}

} // namespace

/**
 * \brief Implementation of get_average_time_per_frame; see the interface.
 */
mf_time get_average_time_per_frame(IMFMediaType &media_type) {
	const frame_rate fps{get_fps(media_type)};

	std::uint64_t result{};
	THROW_IF_FAILED(MFFrameRateToAverageTimePerFrame(fps.rate, fps.scale, &result));

	return mf_time{gsl::narrow<std::int64_t>(result)};
}

namespace {

/**
 * \brief Creates the D3D11 device used by hardware transforms.
 */
wil::com_ptr<ID3D11Device> make_d3d11_device() {
	wil::com_ptr<ID3D11Device> device{};

	static constexpr std::array d3d_feature_levels{
		D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
		D3D_FEATURE_LEVEL_9_3,	D3D_FEATURE_LEVEL_9_2,	D3D_FEATURE_LEVEL_9_1};

	THROW_IF_FAILED_MSG(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
										  d3d_feature_levels.data(),
										  gsl::narrow<std::uint32_t>(d3d_feature_levels.size()), D3D11_SDK_VERSION,
										  std::out_ptr(device), nullptr, nullptr),
						"Direct3D 11 hardware device could not be created");

	return device;
}

/**
 * \brief Creates the DXGI device manager bound to \p d3d11_device.
 */
wil::com_ptr<IMFDXGIDeviceManager> make_d3d_manager(ID3D11Device &d3d11_device, LOG_HANDLE &logger) {
	logger.info(&logger, L"Preparing DirectX Video Acceleration...");

	wil::com_ptr<IMFDXGIDeviceManager> dxgi_device_manager{};

	std::uint32_t reset_token{};
	THROW_IF_FAILED_MSG(MFCreateDXGIDeviceManager(&reset_token, std::out_ptr(dxgi_device_manager)),
						"DXGI device manager could not be created");
	THROW_IF_FAILED_MSG(dxgi_device_manager->ResetDevice(&d3d11_device, reset_token),
						"Direct3D 11 device could not be bound to the DXGI device manager");

	return dxgi_device_manager;
}

/**
 * \brief Creates an empty media type to fill in.
 */
wil::com_ptr<IMFMediaType> make_media_type() {
	wil::com_ptr<IMFMediaType> media_type{};
	THROW_IF_FAILED(MFCreateMediaType(std::out_ptr(media_type)));
	return media_type;
}

/**
 * \brief Enables quality-based VBR on VC-1/WMA encoder attributes.
 */
void enable_quality_vbr(IMFAttributes &attributes, video_quality_value quality) {
	THROW_IF_FAILED(attributes.SetUINT32(MFPKEY_VBRENABLED.fmtid, 1u));
	THROW_IF_FAILED(attributes.SetUINT32(MFPKEY_CONSTRAIN_ENUMERATED_VBRQUALITY.fmtid, 1u));
	THROW_IF_FAILED(attributes.SetUINT32(MFPKEY_DESIRED_VBRQUALITY.fmtid, quality.value));
}

/**
 * \brief Tags a video media type with the color space for its height:
 * BT.601 below 720 lines, BT.2020 from 2160, BT.709 between.
 *
 * AviUtl2 splits the color space by resolution into BT.601, BT.709,
 * and BT.2020 by default. Its settings can change that, and can also
 * switch the default limited range to full range, but the SDK gives
 * no way to learn either setting, so this assumes the automatic
 * choice and the limited range always.
 * \param announce_to When set, the choice is also logged.
 */
void set_color_space(IMFMediaType &media_type, std::size_t height, LOG_HANDLE *announce_to = nullptr) {
	THROW_IF_FAILED(media_type.SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235));

	static constexpr auto is_4k{[](std::size_t h) noexcept -> bool { return h >= 2160; }};
	static constexpr auto is_sd{[](std::size_t h) noexcept -> bool { return h < 720; }};

	if (is_sd(height)) [[unlikely]] {
		if (announce_to)
			announce_to->info(announce_to, L"Color space desires BT.601.");
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_SMPTE170M));
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601));
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709));
	} else if (is_4k(height)) {
		if (announce_to)
			announce_to->info(announce_to, L"Color space desires BT.2020.");
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT2020));
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT2020_10));
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_2020));
	} else {
		if (announce_to)
			announce_to->info(announce_to, L"Color space desires BT.709.");
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709));
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709));
		THROW_IF_FAILED(media_type.SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709));
	}
}

/**
 * \brief Builds the uncompressed video input media type.
 */
wil::com_ptr<IMFMediaType> make_video_input_media_type(video_resolution size, frame_rate fps,
													   acceleration acceleration_mode) {
	const wil::com_ptr<IMFMediaType> input_video_media_type{make_media_type()};

	const auto [width, height]{size};
	const auto [rate, scale]{fps};
	THROW_IF_FAILED(input_video_media_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
	THROW_IF_FAILED(input_video_media_type->SetGUID(MF_MT_SUBTYPE, get_suitable_input_video_format(acceleration_mode)));
	THROW_IF_FAILED(input_video_media_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
	THROW_IF_FAILED(input_video_media_type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, 1u));
	THROW_IF_FAILED(MFSetAttributeSize(input_video_media_type.get(), MF_MT_FRAME_SIZE, width, height));
	THROW_IF_FAILED(MFSetAttributeRatio(input_video_media_type.get(), MF_MT_FRAME_RATE, rate, scale));
	THROW_IF_FAILED(MFSetAttributeRatio(input_video_media_type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1u, 1u));
	set_color_space(*input_video_media_type, height);

	return input_video_media_type;
}

/**
 * \brief Builds the PCM audio input media type.
 *
 * ASF output additionally needs the block alignment and average
 * byte rate spelled out.
 */
wil::com_ptr<IMFMediaType> make_audio_input_media_type(std::uint32_t channel_count, std::uint32_t sampling_rate,
													   container_kind container) {
	const wil::com_ptr<IMFMediaType> input_audio_media_type{make_media_type()};

	THROW_IF_FAILED(input_audio_media_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
	THROW_IF_FAILED(input_audio_media_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM));
	THROW_IF_FAILED(input_audio_media_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, audio_bits_per_sample));
	THROW_IF_FAILED(input_audio_media_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sampling_rate));
	THROW_IF_FAILED(input_audio_media_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channel_count));
	THROW_IF_FAILED(input_audio_media_type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, 1u));

	if (container == container_kind::asf) {
		const std::uint32_t block_alignment{get_pcm_block_alignment(channel_count)};
		THROW_IF_FAILED(input_audio_media_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, block_alignment));
		THROW_IF_FAILED(
			input_audio_media_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, block_alignment * sampling_rate));
		THROW_IF_FAILED(input_audio_media_type->SetUINT32(MF_MT_AVG_BITRATE,
														  sampling_rate * audio_bits_per_sample * channel_count));
	}

	return input_audio_media_type;
}

} // namespace

/**
 * \brief Implementation of make_input_media_types; see the interface.
 */
media_stream_set make_input_media_types(std::optional<video_input> video, std::optional<audio_input> audio,
										acceleration acceleration_mode, container_kind container) {
	if (not video.has_value() and not audio.has_value())
		throw std::invalid_argument{"No input media type to build"};
	if (video.has_value()) {
		if (video->size.width == 0 or video->size.height == 0 or video->size.width % 2 != 0 or
			video->size.height % 2 != 0)
			throw std::invalid_argument{"Video dimensions must be positive and even"};
		if (video->fps.rate == 0 or video->fps.scale == 0)
			throw std::invalid_argument{"Frame rate must be positive"};
	}
	if (audio.has_value() and (audio->channel_count == 0 or audio->sampling_rate == 0))
		throw std::invalid_argument{"Audio channel count and sampling rate must be positive"};

	media_stream_set result;
	if (video.has_value()) {
		result.video =
			media_stream{.input_media_type = make_video_input_media_type(video->size, video->fps, acceleration_mode)};
	}
	if (audio.has_value()) {
		result.audio = media_stream{
			.input_media_type = make_audio_input_media_type(audio->channel_count, audio->sampling_rate, container)};
	}
	return result;
}

namespace {

/**
 * \brief Builds sink-writer attributes, wiring the D3D manager when
 * hardware acceleration is on.
 */
wil::com_ptr<IMFAttributes> make_sink_writer_attributes(acceleration acceleration_mode, IMFSinkWriterCallback &callback,
														LOG_HANDLE &logger) {
	wil::com_ptr<IMFAttributes> attributes{};
	// Capacity is the initial allocation: two attributes always
	// (callback, throttling) plus two more on the hardware path.
	THROW_IF_FAILED(MFCreateAttributes(std::out_ptr(attributes), 4));

	// The callback makes Finalize asynchronous and reports stream
	// errors; throttling is off because the video ring already gates
	// reuse on the processed count.
	THROW_IF_FAILED(attributes->SetUnknown(MF_SINK_WRITER_ASYNC_CALLBACK, &callback));
	THROW_IF_FAILED(attributes->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, 1u));

	if (acceleration_mode == acceleration::hardware) {
		const wil::com_ptr<ID3D11Device> d3d_device{make_d3d11_device()};
		const wil::com_ptr<IMFDXGIDeviceManager> d3d_manager{make_d3d_manager(*d3d_device, logger)};
		THROW_IF_FAILED(attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, 1u));
		THROW_IF_FAILED(attributes->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, d3d_manager.get()));
	}

	return attributes;
}

} // namespace

std::filesystem::path make_temp_path(const std::filesystem::path &directory, std::wstring_view prefix) {
	GUID id{};
	THROW_IF_FAILED(CoCreateGuid(&id));
	return directory / std::format(L"{}{:08X}-{:04X}-{:04X}-{:02X}{:02X}-{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}.tmp",
								   prefix, id.Data1, id.Data2, id.Data3, id.Data4[0], id.Data4[1], id.Data4[2],
								   id.Data4[3], id.Data4[4], id.Data4[5], id.Data4[6], id.Data4[7]);
}

/**
 * \brief Implementation of make_sink_writer; see the interface.
 */
sink_writer_target make_sink_writer(wil::nonnull_zwstring_view output_name, acceleration acceleration_mode,
									IMFSinkWriterCallback &callback, LOG_HANDLE &logger) {
	const wil::com_ptr<IMFAttributes> sink_writer_attributes{
		make_sink_writer_attributes(acceleration_mode, callback, logger)};

	const std::filesystem::path temp_path{make_temp_path(std::filesystem::temp_directory_path(), L"MFOutput-")};

	wil::com_ptr<IMFByteStream> byte_stream{};
	THROW_IF_FAILED(MFCreateFile(MF_ACCESSMODE_READWRITE, MF_OPENMODE_FAIL_IF_EXIST, MF_FILEFLAGS_NONE,
								 temp_path.c_str(), std::out_ptr(byte_stream)));

	wil::com_ptr<IMFSinkWriter> sink_writer{};
	auto temp_cleanup{wil::scope_exit([&] {
		sink_writer.reset();
		byte_stream.reset();
		std::error_code ignored{};
		std::filesystem::remove(temp_path, ignored);
	})};
	THROW_IF_FAILED_MSG(MFCreateSinkWriterFromURL(str_raw_ptr(output_name), byte_stream.get(),
												  sink_writer_attributes.get(), std::out_ptr(sink_writer)),
						"Sink writer could not be created for the output file");

	temp_cleanup.release();
	return sink_writer_target{std::move(sink_writer), std::move(byte_stream), temp_path};
}

/**
 * \brief Implementation of make_video_output_media_type; see the
 * interface. H.264 is pinned to the High profile; the HEVC level is
 * chosen from the picture size and pixel rate.
 */
wil::com_ptr<IMFMediaType> make_video_output_media_type(IMFMediaType &input_media_type,
														const winrt::guid &output_video_format, LOG_HANDLE &logger) {
	const auto [width, height]{get_resolution(input_media_type)};
	const auto [rate, scale]{get_fps(input_media_type)};

	const wil::com_ptr<IMFMediaType> video_media_type{make_media_type()};
	THROW_IF_FAILED(video_media_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
	THROW_IF_FAILED(video_media_type->SetGUID(MF_MT_SUBTYPE, output_video_format));
	THROW_IF_FAILED(MFSetAttributeSize(video_media_type.get(), MF_MT_FRAME_SIZE, width, height));
	THROW_IF_FAILED(MFSetAttributeRatio(video_media_type.get(), MF_MT_FRAME_RATE, rate, scale));
	THROW_IF_FAILED(video_media_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
	set_color_space(*video_media_type, height, &logger);

	switch (get_fourcc(output_video_format)) {
	[[likely]] case FCC('H264'):
		THROW_IF_FAILED(video_media_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High));
		break;
	case FCC('HEVC'): {
		THROW_IF_FAILED(video_media_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH265VProfile_Main_420_8));
		const std::uint64_t picture_size{static_cast<std::uint64_t>(width) * height};
		const long double pixel_rate{static_cast<long double>(picture_size) * rate / scale};
		// HEVC Annex A level limits (MaxLumaPs / MaxLumaSr): 5.1 is
		// 8'912'896 / 534'773'760, 5.2 raises only the sample rate to
		// 1'069'547'520, 6 raises the picture size to 35'651'584 at
		// the same rate, and 6.1 / 6.2 double the rate each time.
		const eAVEncH265VLevel level{picture_size > 35'651'584 or pixel_rate > 2'139'095'040.0L ? eAVEncH265VLevel6_2
									 : pixel_rate > 1'069'547'520.0L							? eAVEncH265VLevel6_1
									 : picture_size > 8'912'896									? eAVEncH265VLevel6
									 : pixel_rate > 534'773'760.0L								? eAVEncH265VLevel5_2
																								: eAVEncH265VLevel5_1};
		THROW_IF_FAILED(video_media_type->SetUINT32(MF_MT_MPEG2_LEVEL, level));
	}
		[[fallthrough]];
	default:
		// Under quality-based VBR this value is completely ignored
		// and meaningless, but some value must be set.
		THROW_IF_FAILED(video_media_type->SetUINT32(MF_MT_AVG_BITRATE, nominal_video_bit_rate));
		break;
	}

	return video_media_type;
}

namespace {

/**
 * \brief Adds an output stream to the sink writer.
 * \return The stream index assigned by the sink writer.
 */
std::uint32_t configure_output(IMFSinkWriter &sink_writer, IMFMediaType &output_media_type) {
	DWORD stream_index{};
	THROW_IF_FAILED(sink_writer.AddStream(&output_media_type, &stream_index));

	return gsl::narrow<std::uint32_t>(stream_index);
}

} // namespace

/**
 * \brief Implementation of make_audio_output_media_type; see the interface.
 */
wil::com_ptr<IMFMediaType> make_audio_output_media_type(IMFMediaType &input_media_type,
														audio_bit_rate_choice output_bit_rate,
														container_kind container) {
	// The container-to-subtype combinations, in one table: MP4
	// carries AAC, ASF carries WMA, and nothing else is produced.
	static const std::array audio_output_formats{std::pair{container_kind::mp4, MFAudioFormat_AAC},
												 std::pair{container_kind::asf, MFAudioFormat_WMAudioV9}};
	const auto format{std::ranges::find(audio_output_formats, container, &std::pair<container_kind, GUID>::first)};
	if (format == audio_output_formats.end())
		throw std::invalid_argument{"Unknown container kind"};

	std::uint32_t channel_count{};
	THROW_IF_FAILED(input_media_type.GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channel_count));
	std::uint32_t sampling_rate{};
	THROW_IF_FAILED(input_media_type.GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sampling_rate));
	if (channel_count == 0 or sampling_rate == 0)
		throw std::invalid_argument{"Audio channel count and sampling rate must be positive"};
	if (container == container_kind::mp4) {
		if (sampling_rate != 44100 and sampling_rate != 48000)
			throw std::invalid_argument{"AAC supports only 44100 or 48000 Hz audio"};
		if (channel_count != 1 and channel_count != 2 and channel_count != 6)
			throw std::invalid_argument{"AAC supports only 1, 2, or 6 audio channels"};
	}

	const wil::com_ptr<IMFMediaType> audio_media_type{make_media_type()};

	THROW_IF_FAILED(audio_media_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
	THROW_IF_FAILED(audio_media_type->SetGUID(MF_MT_SUBTYPE, format->second));
	THROW_IF_FAILED(audio_media_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, channel_count));
	THROW_IF_FAILED(audio_media_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
												audio_bit_rate_kbps(output_bit_rate) * 1'000 / bits_per_byte));
	THROW_IF_FAILED(audio_media_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, sampling_rate));
	THROW_IF_FAILED(audio_media_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, audio_bits_per_sample));

	return audio_media_type;
}

namespace {

/**
 * \brief Sets the video input media type and encoder attributes:
 * quality-based rate control, CABAC for H.264, QVBA for VC-1.
 */
void configure_video_input(IMFSinkWriter &sink_writer, std::uint32_t index, video_quality_value quality,
						   const winrt::guid &output_video_format, IMFMediaType &input_video_media_type) {
	wil::com_ptr<IMFAttributes> encoder_attributes{};
	// Capacity covers the widest branch: H.264 sets five
	// attributes, HEVC four, VC-1 four.
	THROW_IF_FAILED(MFCreateAttributes(std::out_ptr(encoder_attributes), 5));

	switch (get_fourcc(output_video_format)) {
	default:
	[[likely]] case FCC('H264'):
		THROW_IF_FAILED(encoder_attributes->SetUINT32(CODECAPI_AVEncH264CABACEnable, 1u));
		[[fallthrough]];
	case FCC('HEVC'):
		THROW_IF_FAILED(encoder_attributes->SetUINT32(CODECAPI_AVEncMPVDefaultBPictureCount, 2));
		THROW_IF_FAILED(
			encoder_attributes->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_Quality));
		THROW_IF_FAILED(encoder_attributes->SetUINT32(CODECAPI_AVEncCommonQuality, quality.value));
		THROW_IF_FAILED(encoder_attributes->SetUINT32(CODECAPI_AVEncNumWorkerThreads, 0));
		THROW_IF_FAILED(encoder_attributes->SetUINT32(CODECAPI_AVLowLatencyMode, 0u));
		break;
	case FCC('WVC1'):
		THROW_IF_FAILED(encoder_attributes->SetUINT32(MFPKEY_COMPRESSIONOPTIMIZATIONTYPE.fmtid, 1));
		enable_quality_vbr(*encoder_attributes, quality);
		break;
	}

	THROW_IF_FAILED(sink_writer.SetInputMediaType(index, &input_video_media_type, encoder_attributes.get()));
}

/**
 * \brief Sets the audio input media type, with QVBA attributes for WMA.
 */
void configure_audio_input(IMFSinkWriter &sink_writer, std::uint32_t index, video_quality_value quality,
						   container_kind container, IMFMediaType &input_audio_media_type) {
	wil::com_ptr<IMFAttributes> encoder_attributes{};

	if (container == container_kind::asf) {
		// enable_quality_vbr sets exactly three attributes.
		THROW_IF_FAILED(MFCreateAttributes(std::out_ptr(encoder_attributes), 3));
		enable_quality_vbr(*encoder_attributes, quality);
	}

	THROW_IF_FAILED(sink_writer.SetInputMediaType(index, &input_audio_media_type, encoder_attributes.get()));
}

/**
 * \brief Adds and configures the video stream.
 * \return The stream index assigned by the sink writer.
 */
std::uint32_t configure_video_stream(IMFSinkWriter &sink_writer, video_quality_value quality,
									 IMFMediaType &input_media_type, IMFMediaType &output_media_type,
									 const winrt::guid &output_video_format) {
	const std::uint32_t index{configure_output(sink_writer, output_media_type)};
	configure_video_input(sink_writer, index, quality, output_video_format, input_media_type);
	return index;
}

/**
 * \brief Adds and configures the audio stream.
 * \return The stream index assigned by the sink writer.
 */
std::uint32_t configure_audio_stream(IMFSinkWriter &sink_writer, video_quality_value quality,
									 IMFMediaType &input_media_type, IMFMediaType &output_media_type,
									 container_kind container) {
	const std::uint32_t index{configure_output(sink_writer, output_media_type)};
	configure_audio_input(sink_writer, index, quality, container, input_media_type);
	return index;
}

} // namespace

/**
 * \brief Implementation of configure_streams; see the interface.
 */
void configure_streams(IMFSinkWriter &sink_writer, video_quality_value quality, media_stream_set &streams,
					   const std::optional<wil::com_ptr<IMFMediaType>> &output_video_media_type,
					   const std::optional<wil::com_ptr<IMFMediaType>> &output_audio_media_type,
					   const std::optional<winrt::guid> &output_video_format, container_kind container) {
	if (streams.video.has_value() != (output_video_media_type.has_value() and output_video_format.has_value()))
		throw std::invalid_argument{"Video stream and its media types do not match"};
	if (streams.audio.has_value() != output_audio_media_type.has_value())
		throw std::invalid_argument{"Audio stream and its media type do not match"};
	if (not streams.video.has_value() and not streams.audio.has_value())
		throw std::invalid_argument{"No stream to configure"};

	if (streams.video.has_value() and output_video_media_type.has_value() and output_video_format.has_value()) {
		streams.video->index = configure_video_stream(sink_writer, quality, *streams.video->input_media_type,
													  **output_video_media_type, *output_video_format);
	}

	if (streams.audio.has_value() and output_audio_media_type.has_value()) {
		streams.audio->index = configure_audio_stream(sink_writer, quality, *streams.audio->input_media_type,
													  **output_audio_media_type, container);
	}
}

/**
 * \brief Implementation of make_media_buffer; see the interface.
 */
wil::com_ptr<IMFMediaBuffer> make_media_buffer(IMFMediaType &input_media_type, mf_time duration,
											   std::uint32_t minimum_length, std::uint32_t minimum_alignment) {
	wil::com_ptr<IMFMediaBuffer> buffer{};
	THROW_IF_FAILED(MFCreateMediaBufferFromMediaType(&input_media_type, duration.count(), minimum_length,
													 minimum_alignment, std::out_ptr(buffer)));
	return buffer;
}

} // namespace mfoutput::media_types
