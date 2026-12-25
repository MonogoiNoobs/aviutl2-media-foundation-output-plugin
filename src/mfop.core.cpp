/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Implementation of the :core partition: Media Foundation encoding.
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

module mfop;

import :core;
import mfop.mp4_fast_start;

import std;

using namespace std;
using namespace std::chrono;
using namespace std::literals;

using namespace wil;

namespace mfop {

namespace {

constexpr uint32_t audio_bits_per_sample{ 16 };

/**
 * \brief Video frame size in pixels.
 */
struct resolution {
	uint32_t width{};
	uint32_t height{};
};

/**
 * \brief Frame rate as the rational rate/scale.
 */
struct frame_rate {
	uint32_t rate{};
	uint32_t scale{};
};

/**
 * \brief One configured sink-writer stream and its input media type.
 */
struct stream {
	uint32_t index{};
	com_ptr<IMFMediaType> input_media_type;
};

/**
 * \brief The streams an output run uses; either side may be absent.
 */
struct stream_set {
	optional<stream> video;
	optional<stream> audio;
};

using writable_byte_span = gsl::span<std::byte>;
using byte_span = gsl::span<const std::byte>;

/**
 * \brief Media Foundation time: timestamps and durations in
 * 100-nanosecond units.
 */
using mf_time = duration<int64_t, ratio<1, 10'000'000>>;

/**
 * \brief The output request, with OUTPUT_INFO interpreted once.
 *
 * Derived values are fixed at construction and the host callbacks
 * are methods, so the rest of the encoder never touches OUTPUT_INFO
 * directly. Values for an absent medium are zero. The info
 * reference is only valid for the duration of the output call.
 */
struct output_request {
	/**
	 * \brief Interprets and validates the host request.
	 * \param info Host output description; borrowed, not owned.
	 * \throws invalid_argument When there is neither
	 *         video nor audio, or an audio-only extension is chosen
	 *         without audio.
	 */
	explicit output_request(const OUTPUT_INFO& info);

	/**
	 * \brief Fetches one YUY2 frame from the host.
	 * \param frame Zero-based frame number.
	 * \return 2 * width * height bytes, borrowed from the host buffer.
	 */
	byte_span video_frame(int32_t frame) const;

	/**
	 * \brief Fetches one second of interleaved PCM samples from the host.
	 *
	 * func_get_audio counts samples, not bytes; the span covers only
	 * the samples actually returned and is empty at the end.
	 * \param start First sample position to fetch.
	 * \return Borrowed PCM bytes, possibly empty.
	 */
	byte_span audio_samples(int32_t start) const;

	bool is_aborted() const noexcept {
		return info.func_is_abort();
	}

	void report_video_progress(int32_t frame) const noexcept {
		info.func_rest_time_disp(frame, frame_count);
	}

	void report_audio_progress(int32_t sample) const noexcept {
		info.func_rest_time_disp(sample, audio_sample_count);
	}

	void set_buffer_size(int32_t video_size, int32_t audio_size) const noexcept {
		info.func_set_buffer_size(video_size, audio_size);
	}

	const OUTPUT_INFO& info;
	filesystem::path savefile;
	filesystem::path extension;
	bool has_video;
	bool has_audio;
	bool is_audio_extension;
	bool is_asf;
	bool is_mp4;
	resolution video_resolution;
	frame_rate video_frame_rate;
	uint32_t audio_channels;
	uint32_t audio_rate;
	int32_t frame_count;
	int32_t audio_sample_count;
};

/**
 * \brief Sink-writer callback: reports asynchronous errors and
 * signals when the asynchronous Finalize completes.
 *
 * Methods run on sink-writer threads, so the shared state is an
 * event plus an atomic status. OnMarker is unused: marker
 * consumption lags the encoder's processed count enough to stall
 * the video ring, so reuse is gated on GetStatistics instead.
 */
// Both interfaces are listed because winrt::implements answers
// QueryInterface only for the listed ones, and the sink writer
// asks for the base callback interface.
struct sink_writer_callback
	: winrt::implements<sink_writer_callback, IMFSinkWriterCallback2, IMFSinkWriterCallback> {
	LOG_HANDLE* logger;
	unique_event finalized{ EventOptions::ManualReset };
	atomic<HRESULT> finalize_status{ E_FAIL };

	explicit sink_writer_callback(LOG_HANDLE& logger) : logger{ &logger } {}

	HRESULT __stdcall OnFinalize(HRESULT status) noexcept override {
		finalize_status.store(status);
		finalized.SetEvent();
		return S_OK;
	}

	HRESULT __stdcall OnMarker(unsigned long, void*) noexcept override {
		return S_OK;
	}

	HRESULT __stdcall OnStreamError(unsigned long stream_index, HRESULT status) noexcept override {
		try {
			logger->error(logger, format(
				L"Sink writer stream {} failed asynchronously. (0x{:08X})",
				stream_index, bit_cast<uint32_t>(status)
			).data());
		} catch (...) {
			// A callback must not throw across the COM boundary.
		}
		return S_OK;
	}

	HRESULT __stdcall OnTransformChange() noexcept override {
		logger->info(logger, L"Sink writer changed its transform chain.");
		return S_OK;
	}
};

/**
 * \brief One output run: a begun sink writer and its configured streams.
 *
 * Finalize stays an explicit call because its failure has to be
 * reported; abort() is the scope-guard path for every other exit,
 * and the guard is released once Finalize has run.
 */
struct output_session {
	com_ptr<IMFSinkWriter> sink_writer;
	winrt::com_ptr<sink_writer_callback> callback;
	stream_set streams;
	vector<com_ptr<IMFSample>> video_samples;
	vector<int64_t> video_sample_frames;
	vector<com_ptr<IMFSample>> audio_samples;
	vector<int64_t> audio_sample_chunks;
	int64_t audio_submitted{};
	mf_time video_duration{};

	/**
	 * \brief Acquires a reusable video sample for the given frame.
	 * \return The sample, or an empty com_ptr when the host reports
	 * an abort while waiting for a slot to become reusable.
	 */
	com_ptr<IMFSample> acquire_video_sample(const output_request& request, int32_t frame);

	/**
	 * \brief Acquires a reusable audio sample for the next chunk.
	 * \return The sample, or an empty com_ptr when the host reports
	 * an abort while waiting for a slot to become reusable.
	 */
	com_ptr<IMFSample> acquire_audio_sample(
		const output_request& request, uint32_t buffer_size
	);

	/**
	 * \brief Encodes one video frame at its timestamp.
	 * \return False when the host reports an abort.
	 */
	bool write_video(const output_request& request, int32_t frame, bool is_accelerated);

	/**
	 * \brief Encodes the audio starting at the given sample position.
	 * \return False when the host reports an abort.
	 */
	bool write_audio(const output_request& request, int32_t sample, bool report_progress, LOG_HANDLE& logger);

	void end_video_segment();
	void end_audio_segment();

	/**
	 * \brief Finalizes the sink writer and returns its HRESULT as-is.
	 */
	HRESULT finalize() const;

	/**
	 * \brief Best-effort Finalize for the scope-guard path; never throws.
	 */
	void abort(LOG_HANDLE& logger) const noexcept;
};

/**
 * \brief Returns the upper-cased extension of \p path, dot included,
 * so format decisions compare against one spelling.
 */
filesystem::path get_upper_extension(const filesystem::path& path) {
	wstring extension{ path.extension().wstring() };
	ranges::transform(extension, extension.begin(), [](wchar_t c) {
		return toupper(c, locale::classic());
	});
	return extension;
}

output_request::output_request(const OUTPUT_INFO& info) :
	info{ info },
	savefile{ info.savefile },
	extension{ get_upper_extension(savefile) },
	has_video{ cmp_not_equal(info.flag bitand OUTPUT_INFO::FLAG_VIDEO, 0) },
	has_audio{ cmp_not_equal(info.flag bitand OUTPUT_INFO::FLAG_AUDIO, 0) },
	is_audio_extension{ extension == ".WMA" or extension == ".M4A" },
	is_asf{ extension == ".WMV" or extension == ".WMA" },
	is_mp4{ extension == ".MP4" or extension == ".M4A" },
	video_resolution{
		has_video ? gsl::narrow<uint32_t>(info.w) : 0,
		has_video ? gsl::narrow<uint32_t>(info.h) : 0
	},
	video_frame_rate{
		has_video ? gsl::narrow<uint32_t>(info.rate) : 0,
		has_video ? gsl::narrow<uint32_t>(info.scale) : 0
	},
	audio_channels{ has_audio ? gsl::narrow<uint32_t>(info.audio_ch) : 0 },
	audio_rate{ has_audio ? gsl::narrow<uint32_t>(info.audio_rate) : 0 },
	frame_count{ info.n },
	audio_sample_count{ info.audio_n }
{
	if (not has_video and not has_audio)
		throw invalid_argument{ "No input found" };

	if (is_audio_extension and not has_audio)
		throw invalid_argument{ "You've just tried to output audio WITHOUT audio!" };
}

/**
 * \brief Extracts the FourCC from a Media Foundation video format GUID.
 */
constexpr uint32_t get_fourcc(const winrt::guid& video_format) {
	return video_format.Data1;
}

/**
 * \brief Bytes per interleaved PCM sample frame.
 */
constexpr uint32_t get_pcm_block_alignment(
	uint32_t audio_ch,
	uint32_t bit = audio_bits_per_sample
) {
	return (audio_ch * bit) / 8;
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
 * \brief Output codec for an extension: HEVC or H.264 for MP4 by
 * preference, VC-1 for WMV, H.264 as the fallback.
 */
constexpr winrt::guid get_suitable_output_video_format_guid(const output_request& request, bool is_hevc_preferable) {
	if (request.is_mp4) [[likely]] return is_hevc_preferable ? MFVideoFormat_HEVC : MFVideoFormat_H264;
	if (request.is_asf) return MFVideoFormat_WVC1;
	return MFVideoFormat_H264;
}

/**
 * \brief Views \p size bytes at \p begin as a writable byte span.
 *
 * The caller guarantees the storage is alive and that large; this
 * only starts the byte lifetimes for the span.
 */
writable_byte_span to_byte_span(gsl::strict_not_null<void*> begin, size_t size) {
	using std::byte;
	byte* ptr{ start_lifetime_as_array<byte>(begin, size) };
	return { ptr, size };
}

byte_span output_request::video_frame(int32_t frame) const {
	void* ptr{ info.func_get_video(frame, FCC('YUY2')) };
	const size_t size{ 2uz * video_resolution.width * video_resolution.height };
	const gsl::strict_not_null<void*> ptr_not_null{ ptr };
	return to_byte_span(ptr_not_null, size);
}

byte_span output_request::audio_samples(int32_t start) const {
	int32_t actual_samples{};
	void* ptr{ info.func_get_audio(start, info.audio_rate, &actual_samples, WAVE_FORMAT_PCM) };
	if (actual_samples <= 0) return {};

	const gsl::strict_not_null<void*> ptr_not_null{ ptr };
	const size_t byte_count{ gsl::narrow<size_t>(actual_samples) * get_pcm_block_alignment(audio_channels) };
	return to_byte_span(ptr_not_null, byte_count);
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
	const output_request& request,
	optional<winrt::guid> output_video_format,
	bool is_accelerated = false,
	bool is_asf = false
) {
	stream_set result;
	if (request.has_video and output_video_format.has_value()) {
		result.video = stream{ .input_media_type = make_input_media_type(
			request.video_resolution,
			request.video_frame_rate,
			is_accelerated
		) };
	}
	if (request.has_audio) {
		result.audio = stream{ .input_media_type = make_input_media_type(
			request.audio_channels,
			request.audio_rate,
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
 * \brief Creates the sink writer, configures its streams, and begins
 * writing, returning the ready session.
 */
output_session make_session(
	const output_request& request,
	const configure::output_configuration& configuration,
	LOG_HANDLE& logger
) {
	optional<winrt::guid> output_video_format;

	if (request.has_video and not request.is_audio_extension)
		output_video_format = get_suitable_output_video_format_guid(request, configuration.is_hevc_preferable);

	stream_set streams{ make_input_media_types(request, output_video_format, configuration.is_accelerated, request.is_asf) };

	optional<com_ptr<IMFMediaType>> output_video_media_type;
	if (streams.video.has_value() and output_video_format.has_value())
		output_video_media_type = make_output_media_type(*streams.video->input_media_type, output_video_format.value(), logger);

	optional<com_ptr<IMFMediaType>> output_audio_media_type;
	if (streams.audio.has_value())
		output_audio_media_type = make_output_media_type(*streams.audio->input_media_type, configuration.audio_bit_rate, request.is_asf);

	winrt::com_ptr<sink_writer_callback> callback{ winrt::make_self<sink_writer_callback>(logger) };
	com_ptr<IMFSinkWriter> sink_writer{
		make_sink_writer(
			request.savefile.c_str(), configuration.is_accelerated,
			*callback.as<IMFSinkWriterCallback>(), logger
		)
	};

	configure_streams(*sink_writer, configuration.video_quality, configuration.audio_bit_rate, streams, output_video_media_type, output_audio_media_type, output_video_format, request.is_asf);

	THROW_IF_FAILED(sink_writer->BeginWriting());

	return { .sink_writer = move(sink_writer), .callback = move(callback), .streams = move(streams) };
}

/**
 * \brief Allocates a media buffer sized from the input media type.
 */
com_ptr<IMFMediaBuffer> make_media_buffer(
	IMFMediaType& input_media_type,
	mf_time duration,
	uint32_t minimal_length = 0,
	uint32_t minimal_alignment = MF_32_BYTE_ALIGNMENT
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

/**
 * \brief Deinterleaves one YUY2 row into a plane row.
 *
 * Takes the bytes at \p offset (0 for Y, 1 for UV) from each pixel.
 * The auto-vectorizer refuses the strided access (reason 1203), so
 * shuffle explicitly: two 16-byte loads hold 16 pixels, and PSHUFB
 * gathers the wanted bytes into the low half of each.
 */
void deinterleave_row(
	gsl::strict_not_null<const unsigned char* __restrict> src_row,
	gsl::strict_not_null<unsigned char* __restrict> dest_row,
	size_t width,
	size_t offset
) {
	const __m128i mask{ _mm_setr_epi8(
		gsl::narrow<char>(offset + 0), gsl::narrow<char>(offset + 2),
		gsl::narrow<char>(offset + 4), gsl::narrow<char>(offset + 6),
		gsl::narrow<char>(offset + 8), gsl::narrow<char>(offset + 10),
		gsl::narrow<char>(offset + 12), gsl::narrow<char>(offset + 14),
		-1, -1, -1, -1, -1, -1, -1, -1
	) };

	size_t x{};
	for (; x + 16 <= width; x += 16) {
		[[gsl::suppress("bounds.1", justification: "SIMD deinterleave walks the row in 16-pixel steps bounded by the width")]]
		[[gsl::suppress("type.1", justification: "SIMD load reinterprets row bytes as a vector")]]
		const __m128i first{ _mm_loadu_si128(reinterpret_cast<const __m128i*>(src_row.get() + 2 * x)) };
		[[gsl::suppress("bounds.1", justification: "SIMD deinterleave walks the row in 16-pixel steps bounded by the width")]]
		[[gsl::suppress("type.1", justification: "SIMD load reinterprets row bytes as a vector")]]
		const __m128i second{ _mm_loadu_si128(reinterpret_cast<const __m128i*>(src_row.get() + 2 * x + 16)) };
		const __m128i packed{ _mm_unpacklo_epi64(
			_mm_shuffle_epi8(first, mask),
			_mm_shuffle_epi8(second, mask)
		) };
		[[gsl::suppress("bounds.1", justification: "SIMD deinterleave walks the row in 16-pixel steps bounded by the width")]]
		[[gsl::suppress("type.1", justification: "SIMD store reinterprets the destination row as a vector")]]
		_mm_storeu_si128(reinterpret_cast<__m128i*>(dest_row.get() + x), packed);
	}
	for (; x < width; ++x)
		[[gsl::suppress("bounds.1", justification: "Scalar tail of the deinterleave, bounded by the width")]]
		dest_row.get()[x] = src_row.get()[2 * x + offset];
}

/**
 * \brief Copies one YUY2 frame into the locked 2D buffer.
 *
 * For NV12 the frame is deinterleaved straight into the Y and UV
 * planes with SIMD shuffles; otherwise MFCopyImage copies the
 * packed plane. Every plane extent is checked against the locked
 * buffer before writing.
 * \throws invalid_argument On a size mismatch.
 * \throws out_of_range When a plane would leave
 *         the locked buffer.
 */
void copy_frame(const output_request& request, IMFMediaBuffer& buffer, byte_span pixels, bool is_nv12) {
	com_ptr<IMF2DBuffer2> video_2d_buffer{ com_query<IMF2DBuffer2>(&buffer) };

	unsigned char* scanline{};
	unsigned char* buffer_begin{};
	long stride{};
	unsigned long buffer_size{};

	THROW_IF_FAILED(video_2d_buffer->Lock2DSize(MF2DBuffer_LockFlags_Write, &scanline, &stride, &buffer_begin, &buffer_size));
	auto defer{ scope_exit([&] { THROW_IF_FAILED(video_2d_buffer->Unlock2D()); }) };

	const size_t w{ gsl::narrow<size_t>(request.video_resolution.width) };
	const size_t h{ gsl::narrow<size_t>(request.video_resolution.height) };
	if (w == 0 or h == 0 or pixels.size() != 2uz * w * h or (is_nv12 and (w % 2 != 0 or h % 2 != 0)))
		throw invalid_argument{ "Frame size does not match the format" };

	[[gsl::suppress("type.1", justification: "Buffer extent is checked by address arithmetic on the locked 2D buffer")]]
	const intptr_t buffer_begin_addr{ reinterpret_cast<intptr_t>(buffer_begin) };
	const intptr_t buffer_end_addr{ buffer_begin_addr + buffer_size };

	// MFCopyImage copies one plane and knows nothing about the size of
	// the destination buffer, and the NV12 conversion writes planes
	// directly, so check every plane extent before handing over.
	auto checked_plane_begin{ [&](size_t row_bytes, size_t rows, size_t dest_row_offset) -> unsigned char* {
		if (stride == 0 or gsl::narrow<size_t>(abs(stride)) < row_bytes)
			throw invalid_argument{ "2D buffer stride is smaller than a row" };

		[[gsl::suppress("type.1", justification: "Plane extent is checked by address arithmetic before MFCopyImage or direct writes")]]
		const intptr_t first_row{ reinterpret_cast<intptr_t>(scanline) + gsl::narrow<intptr_t>(dest_row_offset) * stride };
		const intptr_t last_row{ first_row + gsl::narrow<intptr_t>(rows - 1) * stride };
		const intptr_t low{ first_row < last_row ? first_row : last_row };
		const intptr_t high{ (first_row < last_row ? last_row : first_row) + gsl::narrow<intptr_t>(row_bytes) };
		if (low < buffer_begin_addr or high > buffer_end_addr)
			throw out_of_range{ "2D buffer is smaller than the frame" };

		[[gsl::suppress("type.1", justification: "Converting the checked plane address back to a byte pointer")]]
		return reinterpret_cast<unsigned char*>(first_row);
	} };

	auto copy_plane{ [&](byte_span src, size_t row_bytes, size_t rows, size_t dest_row_offset) -> void {
		if (src.size() != row_bytes * rows)
			throw invalid_argument{ "Plane size does not match its dimensions" };

		unsigned char* const dest{ checked_plane_begin(row_bytes, rows, dest_row_offset) };
		[[gsl::suppress("type.1", justification: "MFCopyImage takes raw byte pointers; the extent was checked above")]]
		THROW_IF_FAILED(MFCopyImage(
			dest,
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
		[[gsl::suppress("type.1", justification: "YUY2 pixels are accessed as bytes for deinterleaving")]]
		const unsigned char* const __restrict src{ reinterpret_cast<const unsigned char*>(pixels.data()) };

		// Y plane: every other byte of the YUY2 frame.
		unsigned char* const __restrict y_plane{ checked_plane_begin(w, h, 0) };
		for (size_t y = 0; y < h; ++y)
			[[gsl::suppress("bounds.1", justification: "Walking checked plane rows by the buffer stride")]]
			deinterleave_row(
				gsl::make_strict_not_null<const unsigned char* __restrict>(src + y * 2 * w),
				gsl::make_strict_not_null<unsigned char* __restrict>(y_plane + gsl::narrow<ptrdiff_t>(y) * stride),
				w,
				0
			);

		// UV plane: the remaining bytes of the even rows, interleaved
		// U/V, which is exactly the odd bytes in order.
		unsigned char* const __restrict uv_plane{ checked_plane_begin(w, h / 2, h) };
		for (size_t y = 0; y < h / 2; ++y)
			[[gsl::suppress("bounds.1", justification: "Walking checked plane rows by the buffer stride")]]
			deinterleave_row(
				gsl::make_strict_not_null<const unsigned char* __restrict>(src + 2 * y * 2 * w),
				gsl::make_strict_not_null<unsigned char* __restrict>(uv_plane + gsl::narrow<ptrdiff_t>(y) * stride),
				w,
				1
			);
	} else {
		copy_plane(pixels, 2 * w, h, 0);
	}

	// MSDN's a bald-faced liar and seriously values redundancy.
	unsigned long contiguous_length{};
	THROW_IF_FAILED(video_2d_buffer->GetContiguousLength(&contiguous_length));

	THROW_IF_FAILED(buffer.SetCurrentLength(contiguous_length));
}

com_ptr<IMFSample> output_session::acquire_video_sample(const output_request& request, int32_t frame) {
	// Reuse a bounded ring of samples and their frame buffers.
	// Allocating a fresh buffer per frame grows the process heap
	// without bound, and samples from IMFVideoSampleAllocatorEx never
	// return to its pool in this pipeline. A slot is reused only after
	// the sink writer reports that frame as processed, so the encoder
	// is done reading it.
	constexpr size_t ring_size{ 64 };
	if (video_samples.empty()) {
		video_samples.resize(ring_size);
		video_sample_frames.assign(ring_size, -1);
	}
	const size_t slot{ gsl::narrow<size_t>(frame) % ring_size };
	if (video_samples.at(slot)) {
		while (true) {
			MF_SINK_WRITER_STATISTICS stats{ .cb = gsl::narrow<DWORD>(sizeof(stats)) };
			THROW_IF_FAILED(sink_writer->GetStatistics(streams.video->index, &stats));
			if (stats.qwNumSamplesProcessed > gsl::narrow<uint64_t>(video_sample_frames.at(slot)))
				break;
			if (request.is_aborted()) return {};
			this_thread::sleep_for(1ms);
		}
	} else {
		com_ptr<IMFSample> sample{};
		THROW_IF_FAILED(MFCreateSample(out_ptr(sample)));
		THROW_IF_FAILED(sample->AddBuffer(
			make_media_buffer(*streams.video->input_media_type, video_duration).get()
		));
		video_samples.at(slot) = move(sample);
	}
	video_sample_frames.at(slot) = frame;
	return video_samples.at(slot);
}

bool output_session::write_video(const output_request& request, int32_t frame, bool is_accelerated) {
	if (request.is_aborted()) return false;

	request.report_video_progress(frame);

	const com_ptr<IMFSample> sample{ acquire_video_sample(request, frame) };
	if (not sample) return false;

	com_ptr<IMFMediaBuffer> buffer{};
	THROW_IF_FAILED(sample->GetBufferByIndex(0, out_ptr(buffer)));
	const byte_span yuy2{ request.video_frame(frame) };
	copy_frame(request, *buffer, yuy2, is_accelerated);

	THROW_IF_FAILED(sample->SetSampleTime((video_duration * frame).count()));
	THROW_IF_FAILED(sample->SetSampleDuration(video_duration.count()));
	THROW_IF_FAILED(sink_writer->WriteSample(streams.video->index, sample.get()));
	return true;
}

/**
 * \brief Copies PCM bytes into the locked media buffer.
 */
void copy_wave(IMFMediaBuffer& buffer, byte_span pcm) {
	unsigned char* buffer_begin{};
	unsigned long buffer_size{};

	// Despite Lock2DSize, the 3rd arg set null, but MSDN says it's OK.
	THROW_IF_FAILED(buffer.Lock(&buffer_begin, &buffer_size, nullptr));
	auto defer{ scope_exit([&] { buffer.Unlock(); }) };

	if (buffer_size < pcm.size())
		throw out_of_range{ "Audio buffer is smaller than the sample" };

	const gsl::strict_not_null<unsigned char*> buffer_begin_not_null{ buffer_begin };
	const writable_byte_span dest{ to_byte_span(buffer_begin_not_null, buffer_size) };

	ranges::copy(pcm, dest.begin());

	THROW_IF_FAILED(buffer.SetCurrentLength(gsl::narrow<unsigned long>(pcm.size())));
}

/**
 * \brief Fetches and writes one second of audio from sample \p n.
 * \return False when the host reports an abort, or when no
 *         samples remain.
 */
bool output_session::write_audio(
	const output_request& request, int32_t n, bool report_progress, LOG_HANDLE& logger
) {
	const stream& stream{ *streams.audio };
	if (request.is_aborted()) return false;

	if (report_progress) request.report_audio_progress(n);

	const byte_span audio_data{ request.audio_samples(n) };
	if (audio_data.empty()) {
		// Empty is expected only at the end; anywhere else it leaves a
		// silent gap in the stream, which SendStreamTick exists for.
		logger.warn(&logger, format(
			L"Audio gap: no samples at {} of {}.", n, request.audio_sample_count
		).data());
		return true;
	}

	const size_t actual_samples{ audio_data.size() / get_pcm_block_alignment(request.audio_channels) };
	const int32_t expected_samples{ min<int32_t>(
		gsl::narrow<int32_t>(request.audio_rate), request.audio_sample_count - n
	) };
	if (actual_samples < gsl::narrow<size_t>(expected_samples)) {
		logger.warn(&logger, format(
			L"Audio gap: {} of {} samples at {} of {}.",
			actual_samples, expected_samples, n, request.audio_sample_count
		).data());
	}

	const mf_time sample_duration{ 10'000'000LL * gsl::narrow<int64_t>(actual_samples) / request.audio_rate };
	const mf_time sample_time{ 10'000'000LL * n / request.audio_rate };

	const uint32_t buffer_size{ gsl::narrow<uint32_t>(
		request.audio_rate * get_pcm_block_alignment(request.audio_channels)
	) };
	const com_ptr<IMFSample> sample{ acquire_audio_sample(request, buffer_size) };
	if (not sample) return false;

	com_ptr<IMFMediaBuffer> buffer{};
	THROW_IF_FAILED(sample->GetBufferByIndex(0, out_ptr(buffer)));
	copy_wave(*buffer, audio_data);

	THROW_IF_FAILED(sample->SetSampleTime(sample_time.count()));
	THROW_IF_FAILED(sample->SetSampleDuration(sample_duration.count()));
	THROW_IF_FAILED(sink_writer->WriteSample(stream.index, sample.get()));
	++audio_submitted;
	return true;
}

com_ptr<IMFSample> output_session::acquire_audio_sample(
	const output_request& request, uint32_t buffer_size
) {
	// Same ring as the video path: a fresh buffer per second grows
	// the process heap without bound over a long output. Slots are
	// keyed by submission order, not by timestamp, so a skipped
	// empty chunk cannot stall the reuse gate.
	constexpr size_t ring_size{ 8 };
	if (audio_samples.empty()) {
		audio_samples.resize(ring_size);
		audio_sample_chunks.assign(ring_size, -1);
	}
	const size_t slot{ gsl::narrow<size_t>(audio_submitted) % ring_size };
	if (audio_samples.at(slot)) {
		while (true) {
			MF_SINK_WRITER_STATISTICS stats{ .cb = gsl::narrow<DWORD>(sizeof(stats)) };
			THROW_IF_FAILED(sink_writer->GetStatistics(streams.audio->index, &stats));
			if (stats.qwNumSamplesProcessed > gsl::narrow<uint64_t>(audio_sample_chunks.at(slot)))
				break;
			if (request.is_aborted()) return {};
			this_thread::sleep_for(1ms);
		}
	} else {
		com_ptr<IMFSample> sample{};
		THROW_IF_FAILED(MFCreateSample(out_ptr(sample)));
		THROW_IF_FAILED(sample->AddBuffer(make_media_buffer(
			*streams.audio->input_media_type, mf_time{ 10'000'000 }, buffer_size
		).get()));
		audio_samples.at(slot) = move(sample);
	}
	audio_sample_chunks.at(slot) = audio_submitted;
	return audio_samples.at(slot);
}

void output_session::end_video_segment() {
	THROW_IF_FAILED(sink_writer->NotifyEndOfSegment(streams.video->index));
}

void output_session::end_audio_segment() {
	THROW_IF_FAILED(sink_writer->NotifyEndOfSegment(streams.audio->index));
}

HRESULT output_session::finalize() const {
	const HRESULT hr{ sink_writer->Finalize() };
	if (FAILED(hr)) return hr;

	// With a callback set, Finalize completes asynchronously.
	callback->finalized.wait();
	return callback->finalize_status.load();
}

void output_session::abort(LOG_HANDLE& logger) const noexcept {
	try {
		logger.info(&logger, L"Aborting...");
		const HRESULT hr{ finalize() };
		if (FAILED(hr)) {
			logger.error(&logger, format(L"Finalize failed. (0x{:08X})", bit_cast<uint32_t>(hr)).data());
		}
	} catch (...) {
		// abort() runs from a scope guard; it must not throw.
	}
}

/**
 * \brief Starts Media Foundation; the returned guard calls MFShutdown.
 */
[[nodiscard("MFShutdown() couldn't be called.")]]
inline auto MFStartup(unsigned long flags = MFSTARTUP_FULL) {
	THROW_IF_FAILED(::MFStartup(MF_VERSION, flags));
	return unique_call<decltype(&::MFShutdown), ::MFShutdown>{};
}

/**
 * \brief Logs the effective encoder settings for the run.
 */
void log_configuration(const configure::output_configuration& configuration, LOG_HANDLE& logger) {
	logger.info(&logger, format(
		L"MP4 video format: {}; Quality: {}; Audio bit rate: {}kbps; Acceleration: {}",
		configuration.is_hevc_preferable ? L"HEVC" : L"H.264",
		configuration.video_quality,
		(1 << 5) * (3 + configuration.audio_bit_rate),
		configuration.is_accelerated
	).data());
}

}

/**
 * \brief Implementation of mfop::output_file; see the :core interface.
 */
bool output_file(
	const OUTPUT_INFO& info,
	const configure::output_configuration& configuration,
	LOG_HANDLE& logger
) noexcept {
	// Nothing may throw out of here: the caller is a noexcept plugin entry
	// point, and an escaping exception terminates AviUtl2 instead of
	// reporting a failed output.
	try {
		const output_request request{ info };

		auto com_cleanup{ CoInitializeEx() };
		auto mf_cleanup{ MFStartup() };

		output_session session{ make_session(request, configuration, logger) };
		auto deferred_abort{ scope_exit([&] { session.abort(logger); }) };

		log_configuration(configuration, logger);

		request.set_buffer_size(8, 8);

		if (session.streams.video.has_value()) {
			session.video_duration = get_average_time_per_frame(*session.streams.video->input_media_type);
			logger.info(&logger, L"Video stream found.");
		}
		if (session.streams.audio.has_value())
			logger.info(&logger, L"Audio stream found.");

		// Interleave by timestamp. Sending all video and then all audio
		// forces the muxer to buffer one stream while waiting for the other.
		int32_t frame{ 0 };
		int32_t sample{ 0 };
		bool video_ended{ false };
		bool audio_ended{ false };
		while ((session.streams.video.has_value() and frame < request.frame_count)
			or (session.streams.audio.has_value() and sample < request.audio_sample_count)) {
			if (session.streams.video.has_value() and frame >= request.frame_count and not video_ended) {
				session.end_video_segment();
				video_ended = true;
			}
			if (session.streams.audio.has_value() and sample >= request.audio_sample_count and not audio_ended) {
				session.end_audio_segment();
				audio_ended = true;
			}

			const bool take_video{ [&] {
				if (not session.streams.audio.has_value() or sample >= request.audio_sample_count) return true;
				if (not session.streams.video.has_value() or frame >= request.frame_count) return false;
				const mf_time video_time{ session.video_duration * frame };
				const mf_time audio_time{ 10'000'000LL * sample / request.audio_rate };
				return video_time <= audio_time;
			}() };

			if (take_video and session.streams.video.has_value()) {
				if (not session.write_video(request, frame, configuration.is_accelerated))
					return false;
				++frame;
			} else if (session.streams.audio.has_value()) {
				if (not session.write_audio(request, sample, not session.streams.video.has_value(), logger))
					return false;
				sample += gsl::narrow<int32_t>(request.audio_rate);
			}
		}

		logger.info(&logger, L"Finalizing. It may take a while...");
		const HRESULT finalize_hr{ session.finalize() };
		deferred_abort.release();
		if (FAILED(finalize_hr)) {
			logger.error(&logger, format(L"Finalize failed. (0x{:08X})", bit_cast<uint32_t>(finalize_hr)).data());
			return false;
		}

		if (request.is_mp4) {
			bool relocated{ false };
			try {
				relocated = mp4_fast_start::relocate_moov_before_mdat(request.savefile);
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
	} catch (const ResultException& failed) {
		try {
			// what() carries the error code and the throw location.
			logger.error(&logger, winrt::to_hstring(failed.what()).c_str());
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
