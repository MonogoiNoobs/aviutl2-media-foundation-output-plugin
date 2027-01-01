/**
 * \copyright	SPDX-License-Identifier: MIT
 * \year		2025-2026
 * \author		Shion Yorigami <62567343+MonogoiNoobs@users.noreply.github.com>
 * \file
 * \brief Implementation of the :core partition: Media Foundation encoding.
 */

module;

#include <Windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <gsl/dyn_array>
#include <gsl/narrow>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>

#include <aviutl2_sdk/logger2.h>
#include <aviutl2_sdk/output2.h>

#include <wil/com.h>
#include <wil/resource.h>
#include <wil/result_macros.h>
#include <wil/safecast.h>
#include <wil/stl.h>
#include <wil/win32_helpers.h>

#include <winrt/base.h>

#pragma comment(lib, "Mfplat")
#pragma comment(lib, "Mfreadwrite")
#pragma comment(lib, "Mfuuid")
#pragma comment(lib, "windowsapp")

module mfoutput;

import :core;
import mfoutput.frame_conversion;
import mfoutput.media_types;
import mfoutput.mp4_fast_start;

import std;

using mfoutput::frame_conversion::byte_span;
using mfoutput::frame_conversion::pixel_format;
using mfoutput::frame_conversion::to_byte_span;
using mfoutput::frame_conversion::writable_byte_span;

using mfoutput::media_types::acceleration;
using mfoutput::media_types::audio_bit_rate_kbps;
using mfoutput::media_types::configure_streams;
using mfoutput::media_types::container_kind;
using mfoutput::media_types::frame_rate;
using mfoutput::media_types::get_average_time_per_frame;
using mfoutput::media_types::get_pcm_block_alignment;
using mfoutput::media_types::make_audio_output_media_type;
using mfoutput::media_types::make_input_media_types;
using mfoutput::media_types::make_media_buffer;
using mfoutput::media_types::make_sink_writer;
using mfoutput::media_types::make_temp_path;
using mfoutput::media_types::make_video_output_media_type;
using mfoutput::media_types::media_stream;
using mfoutput::media_types::media_stream_set;
using mfoutput::media_types::mf_time;
using mfoutput::media_types::sink_writer_target;
using mfoutput::media_types::video_resolution;

namespace mfoutput {

namespace {

/** \brief Reusable video samples kept in flight.
 *
 * This is the memory bound for the video ring: at most this many
 * frame buffers exist, whatever the frame count. 64 was kept
 * because measured committed memory stayed flat over a full
 * encode at this size, while a fresh buffer per frame grew it
 * without bound; the count is not scaled by resolution.
 */
constexpr std::size_t video_ring_size{64};

/** \brief Reusable audio samples kept in flight (one second each). */
constexpr std::size_t audio_ring_size{8};

/** \brief Host video frames buffered ahead of the encoder. */
constexpr int video_buffer_frames{8};

/** \brief Host audio seconds buffered ahead of the encoder. */
constexpr int audio_buffer_seconds{8};

/** \brief How often a full sample ring re-checks for a free slot. */
constexpr std::chrono::milliseconds slot_poll_interval{1};

/** \brief Longest wait for a ring slot to become reusable. */
constexpr std::chrono::seconds slot_wait_timeout{30};

/** \brief Longest wait for the asynchronous Finalize to complete. */
constexpr std::chrono::seconds finalize_wait_timeout{60};

/** \brief Media Foundation time units per second. */
constexpr std::int64_t mf_time_units_per_second{10'000'000};

/** \brief Preferred MP4 video codec from the configuration. */
enum struct video_codec_preference { h264, hevc };

/** \brief Whether write_audio reports progress to the host. */
enum struct progress_reporting { suppress, report };

/** \brief The stored acceleration flag as the typed choice. */
constexpr acceleration to_acceleration(bool is_accelerated) noexcept {
	return is_accelerated ? acceleration::hardware : acceleration::software;
}

/**
 * \brief The output path, rejecting a missing one at the entry.
 */
std::filesystem::path checked_savefile(wil::nonnull_zwstring_view savefile) {
	if (savefile.empty())
		throw std::invalid_argument{"No output path"};
	return savefile.c_str();
}

/**
 * \brief A video dimension: positive and even when the video is
 * encoded (YUY2/NV12 chroma is shared between pixel pairs), zero
 * when it is not.
 */
std::uint32_t checked_dimension(int value, bool encoded) {
	if (not encoded)
		return 0;
	if (value <= 0 or value % 2 != 0)
		throw std::invalid_argument{"Video dimensions must be positive and even"};
	return gsl::narrow<std::uint32_t>(value);
}

/**
 * \brief A positive host value (frame rate, channel count, sample
 * rate) when its medium is present, zero when it is not.
 */
std::uint32_t checked_positive(int value, bool present, wil::nonnull_zstring_view message) {
	if (not present)
		return 0;
	if (value <= 0)
		throw std::invalid_argument{message.data()};
	return gsl::narrow<std::uint32_t>(value);
}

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
	 *         video nor audio, an audio-only extension is chosen
	 *         without audio, the path or a needed host callback is
	 *         missing, dimensions are not positive and even, or a
	 *         frame/sample count or rate is not positive. An
	 *         unknown extension is treated as .mp4.
	 */
	explicit output_request(const OUTPUT_INFO &info);

	/**
	 * \brief Fetches one YUY2 frame from the host.
	 * \param frame Zero-based frame number.
	 * \return 2 * width * height bytes, borrowed from the host buffer.
	 */
	byte_span video_frame(int frame) const;

	/**
	 * \brief Fetches one second of interleaved PCM samples from the host.
	 *
	 * func_get_audio counts samples, not bytes; the span covers only
	 * the samples actually returned and is empty at the end.
	 * \param start First sample position to fetch.
	 * \return Borrowed PCM bytes, possibly empty.
	 */
	byte_span audio_samples(int start) const;

	bool is_aborted() const noexcept { return info.func_is_abort(); }

	void report_video_progress(int frame) const noexcept { info.func_rest_time_disp(frame, frame_count); }

	void report_audio_progress(int sample) const noexcept { info.func_rest_time_disp(sample, audio_sample_count); }

	void set_buffer_size(int video_size, int audio_size) const noexcept {
		info.func_set_buffer_size(video_size, audio_size);
	}

	const OUTPUT_INFO &info;
	std::filesystem::path savefile;
	std::filesystem::path extension;
	bool has_video;
	bool has_audio;
	bool is_audio_extension;
	bool is_asf;
	bool is_mp4;
	video_resolution video_resolution;
	frame_rate video_frame_rate;
	std::uint32_t audio_channels;
	std::uint32_t audio_rate;
	std::int32_t frame_count;
	std::int32_t audio_sample_count;
};

/**
 * \brief Sink-writer callback: reports asynchronous errors and
 * signals when the asynchronous Finalize completes.
 *
 * Methods run on sink-writer threads, so the shared state is an
 * event plus atomic statuses. Lifetime is the COM reference
 * count from winrt::implements: the session and the sink writer
 * each hold a reference, so the callback outlives both the
 * asynchronous Finalize and any in-flight stream error. No
 * method throws across the COM boundary; a failure while
 * reporting is kept in stream_error instead. OnMarker is unused: marker
 * consumption lags the encoder's processed count enough to stall
 * the video ring, so reuse is gated on GetStatistics instead.
 */
// Both interfaces are listed because winrt::implements answers
// QueryInterface only for the listed ones, and the sink writer
// asks for the base callback interface.
struct sink_writer_callback : winrt::implements<sink_writer_callback, IMFSinkWriterCallback2, IMFSinkWriterCallback> {
	LOG_HANDLE *logger;
	wil::unique_event finalized{wil::EventOptions::ManualReset};
	std::atomic<HRESULT> finalize_status{E_FAIL};
	std::atomic<HRESULT> stream_error{S_OK};

	explicit sink_writer_callback(LOG_HANDLE &logger) : logger{&logger} {}

	STDMETHODIMP OnFinalize(HRESULT status) noexcept override final {
		finalize_status.store(status);
		finalized.SetEvent();
		return S_OK;
	}

	STDMETHODIMP OnMarker(DWORD, LPVOID) noexcept override final { return S_OK; }

	STDMETHODIMP OnStreamError(DWORD stream_index, HRESULT status) noexcept override final {
		HRESULT expected{S_OK};
		stream_error.compare_exchange_strong(expected, status);
		try {
			logger->error(logger, std::format(L"Sink writer stream {} failed asynchronously. (0x{:08X})", stream_index,
											  std::bit_cast<std::uint32_t>(status))
									  .data());
		} catch (...) {
			// A callback must not throw across the COM boundary.
			try {
				logger->error(logger, std::format(L"Reporting the stream error threw. (0x{:08X})",
												  std::bit_cast<std::uint32_t>(wil::ResultFromCaughtException()))
										  .data());
			} catch (...) {
			}
		}
		return S_OK;
	}

	STDMETHODIMP OnTransformChange() noexcept override final {
		try {
			logger->info(logger, L"Sink writer changed its transform chain.");
		} catch (...) {
			HRESULT expected{S_OK};
			stream_error.compare_exchange_strong(expected, wil::ResultFromCaughtException());
		}
		return S_OK;
	}
};

/**
 * \brief A bounded ring of reusable samples for one stream.
 *
 * Allocating a fresh buffer per frame or per second grows the
 * process heap without bound, and samples from
 * IMFVideoSampleAllocatorEx never return to its pool in this
 * pipeline. A slot is reused only after the sink writer reports
 * that ordinal as processed, so the encoder is done reading it.
 * Ordinals are submission order, not timestamps, so a skipped
 * empty audio chunk cannot stall the reuse gate.
 */
struct sample_ring {
	struct ring_slot {
		wil::com_ptr<IMFSample> sample;
		std::int64_t ordinal{-1};
	};
	gsl::dyn_array<ring_slot> slots;

	explicit sample_ring(std::size_t ring_size) : slots(ring_size) {}

	/**
	 * \brief Acquires the reusable sample for \p ordinal, creating
	 * it with \p make_buffer on first use of the slot.
	 * \return The sample, or an empty com_ptr when the host reports
	 * an abort while waiting for the slot to become reusable.
	 * \throws std::runtime_error when no slot becomes reusable
	 *         within slot_wait_timeout; the abort check runs on
	 *         the same poll interval.
	 *
	 * The slot ordinal is not recorded here: it is the reuse
	 * gate, so it must name a sample the sink writer actually
	 * accepted. Call mark_submitted after a successful
	 * WriteSample.
	 */
	template <typename MakeBuffer>
		requires std::invocable<MakeBuffer> &&
				 std::convertible_to<std::invoke_result_t<MakeBuffer>, wil::com_ptr<IMFMediaBuffer>>
	wil::com_ptr<IMFSample> acquire(IMFSinkWriter &sink_writer, DWORD stream_index, const output_request &request,
									std::int64_t ordinal, MakeBuffer &&make_buffer) {
		const std::size_t slot_index{gsl::narrow<std::size_t>(ordinal) % slots.size()};
		ring_slot &slot{gsl::at(slots, slot_index)};
		if (slot.sample) {
			const std::chrono::steady_clock::time_point deadline{std::chrono::steady_clock::now() + slot_wait_timeout};
			while (true) {
				MF_SINK_WRITER_STATISTICS stats{.cb = wil::safe_cast<DWORD>(sizeof(stats))};
				THROW_IF_FAILED(sink_writer.GetStatistics(stream_index, &stats));
				if (std::cmp_greater(stats.qwNumSamplesProcessed, slot.ordinal))
					break;
				if (request.is_aborted())
					return {};
				if (std::chrono::steady_clock::now() >= deadline)
					throw std::runtime_error{"Timed out waiting for a reusable sample slot"};
				std::this_thread::sleep_for(slot_poll_interval);
			}
		} else {
			wil::com_ptr<IMFSample> sample{};
			THROW_IF_FAILED(MFCreateSample(std::out_ptr(sample)));
			THROW_IF_FAILED(sample->AddBuffer(make_buffer().get()));
			slot.sample = std::move(sample);
		}
		return slot.sample;
	}

	/** \brief Records \p ordinal as submitted, arming the reuse gate. */
	void mark_submitted(std::int64_t ordinal) {
		gsl::at(slots, gsl::narrow<std::size_t>(ordinal) % slots.size()).ordinal = ordinal;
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
	wil::com_ptr<IMFSinkWriter> sink_writer;
	wil::com_ptr<IMFByteStream> byte_stream;
	std::filesystem::path temp_path;
	winrt::com_ptr<sink_writer_callback> callback;
	media_stream_set streams;
	sample_ring video_ring{video_ring_size};
	sample_ring audio_ring{audio_ring_size};
	std::int64_t audio_submitted{};
	mf_time video_duration{};

	/**
	 * \brief Encodes one video frame at its timestamp.
	 * \return False when the host reports an abort.
	 */
	bool write_video(const output_request &request, std::int32_t frame, acceleration acceleration_mode);

	/**
	 * \brief Encodes the audio starting at the given sample position.
	 * \return False when the host reports an abort.
	 */
	bool write_audio(const output_request &request, std::int32_t sample, progress_reporting progress,
					 LOG_HANDLE &logger);

	/**
	 * \brief Stamps and submits one filled sample.
	 *
	 * The ring ordinal is recorded only after WriteSample succeeds,
	 * so the reuse gate names a sample the sink writer accepted.
	 */
	void submit_sample(sample_ring &ring, DWORD stream_index, IMFSample &sample, mf_time sample_time,
					   mf_time sample_duration, std::int64_t ordinal) const;

	void end_video_segment();
	void end_audio_segment();

	/**
	 * \brief Finalizes the sink writer and returns its HRESULT as-is.
	 */
	HRESULT finalize() const;

	/**
	 * \brief Best-effort Finalize for the scope-guard path; never throws.
	 */
	void abort(LOG_HANDLE &logger) noexcept;
};

/**
 * \brief Whether \p extension matches \p expected, dot included,
 * ignoring case: an extension is a file-name identifier, so the
 * comparison is ordinal rather than locale-sensitive.
 */
bool extension_equals(const std::filesystem::path &extension, std::wstring_view expected) noexcept {
	return wil::compare_string_ordinal(extension.native(), expected, true) == 0;
}

output_request::output_request(const OUTPUT_INFO &info)
	: info{info}, savefile{checked_savefile(info.savefile ? wil::nonnull_zwstring_view{info.savefile}
														  : wil::nonnull_zwstring_view{})},
	  extension{savefile.extension()}, has_video{WI_IsFlagSet(info.flag, OUTPUT_INFO::FLAG_VIDEO)},
	  has_audio{WI_IsFlagSet(info.flag, OUTPUT_INFO::FLAG_AUDIO)},
	  is_audio_extension{extension_equals(extension, L".wma") or extension_equals(extension, L".m4a")},
	  is_asf{extension_equals(extension, L".wmv") or extension_equals(extension, L".wma")},
	  // An unknown extension is treated as .mp4.
	  is_mp4{not is_asf}, video_resolution{checked_dimension(info.w, has_video and not is_audio_extension),
										   checked_dimension(info.h, has_video and not is_audio_extension)},
	  video_frame_rate{
		  checked_positive(info.rate, has_video and not is_audio_extension, "Frame rate must be positive"),
		  checked_positive(info.scale, has_video and not is_audio_extension, "Frame rate must be positive")},
	  audio_channels{checked_positive(info.audio_ch, has_audio, "Audio channel count must be positive")},
	  audio_rate{checked_positive(info.audio_rate, has_audio, "Audio sampling rate must be positive")},
	  frame_count{info.n}, audio_sample_count{info.audio_n} {
	if (not has_video and not has_audio)
		throw std::invalid_argument{"No input found"};

	if (is_audio_extension and not has_audio)
		throw std::invalid_argument{"You've just tried to output audio WITHOUT audio!"};

	if (has_video and not is_audio_extension and frame_count <= 0)
		throw std::invalid_argument{"Frame count must be positive"};
	if (has_audio and audio_sample_count <= 0)
		throw std::invalid_argument{"Audio sample count must be positive"};
	if (info.func_is_abort == nullptr or info.func_rest_time_disp == nullptr or info.func_set_buffer_size == nullptr or
		(has_video and not is_audio_extension and info.func_get_video == nullptr) or
		(has_audio and info.func_get_audio == nullptr))
		throw std::invalid_argument{"Missing host callback"};

	if (has_audio and not is_asf) {
		if (audio_rate != 44100 and audio_rate != 48000)
			throw std::invalid_argument{"AAC supports only 44100 or 48000 Hz audio"};
		if (audio_channels != 1 and audio_channels != 2 and audio_channels != 6)
			throw std::invalid_argument{"AAC supports only 1, 2, or 6 audio channels"};
	}
}

/**
 * \brief Output codec for an extension: VC-1 for ASF, otherwise
 * HEVC or H.264 by preference (an unknown extension is .mp4).
 */
constexpr winrt::guid get_suitable_output_video_format_guid(const output_request &request,
															video_codec_preference preference) noexcept {
	if (request.is_asf)
		return MFVideoFormat_WVC1;
	return preference == video_codec_preference::hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264;
}

byte_span output_request::video_frame(int frame) const {
	void *ptr{info.func_get_video(frame, FCC('YUY2'))};
	const std::size_t size{2uz * video_resolution.width * video_resolution.height};
	const gsl::strict_not_null<void *> ptr_not_null{ptr};
	return to_byte_span(ptr_not_null, size);
}

byte_span output_request::audio_samples(int start) const {
	int actual_samples{};
	void *ptr{info.func_get_audio(start, info.audio_rate, &actual_samples, WAVE_FORMAT_PCM)};
	if (actual_samples <= 0)
		return {};

	const gsl::strict_not_null<void *> ptr_not_null{ptr};
	const std::size_t byte_count{gsl::narrow<std::size_t>(actual_samples) * get_pcm_block_alignment(audio_channels)};
	return to_byte_span(ptr_not_null, byte_count);
}

/**
 * \brief Creates the sink writer, configures its streams, and begins
 * writing, returning the ready session.
 */
output_session make_session(const output_request &request, const configure::output_configuration &configuration,
							LOG_HANDLE &logger) {
	std::optional<winrt::guid> output_video_format;

	if (request.has_video and not request.is_audio_extension)
		output_video_format = get_suitable_output_video_format_guid(
			request, configuration.prefers_hevc ? video_codec_preference::hevc : video_codec_preference::h264);

	media_stream_set streams{make_input_media_types(
		request.has_video and output_video_format.has_value()
			? std::optional<media_types::video_input>{media_types::video_input{request.video_resolution,
																			   request.video_frame_rate}}
			: std::nullopt,
		request.has_audio ? std::optional<media_types::audio_input>{media_types::audio_input{request.audio_channels,
																							 request.audio_rate}}
						  : std::nullopt,
		to_acceleration(configuration.is_accelerated), request.is_asf ? container_kind::asf : container_kind::mp4)};

	std::optional<wil::com_ptr<IMFMediaType>> output_video_media_type;
	if (streams.video.has_value() and output_video_format.has_value())
		output_video_media_type =
			make_video_output_media_type(*streams.video->input_media_type, output_video_format.value(), logger);

	std::optional<wil::com_ptr<IMFMediaType>> output_audio_media_type;
	if (streams.audio.has_value())
		output_audio_media_type =
			make_audio_output_media_type(*streams.audio->input_media_type, configuration.audio_bit_rate,
										 request.is_asf ? container_kind::asf : container_kind::mp4);

	winrt::com_ptr<sink_writer_callback> callback{winrt::make_self<sink_writer_callback>(logger)};
	sink_writer_target target{make_sink_writer(request.savefile.c_str(), to_acceleration(configuration.is_accelerated),
											   *callback.as<IMFSinkWriterCallback>(), logger)};
	wil::com_ptr<IMFSinkWriter> const &sink_writer{target.sink_writer};
	auto temp_cleanup{wil::scope_exit([&] {
		target.sink_writer.reset();
		target.byte_stream.reset();
		std::error_code ignored{};
		std::filesystem::remove(target.temp_path, ignored);
	})};

	configure_streams(*sink_writer, configuration.video_quality, streams, output_video_media_type,
					  output_audio_media_type, output_video_format,
					  request.is_asf ? container_kind::asf : container_kind::mp4);

	THROW_IF_FAILED(sink_writer->BeginWriting());

	output_session session{.sink_writer = std::move(target.sink_writer),
						   .byte_stream = std::move(target.byte_stream),
						   .temp_path = std::move(target.temp_path),
						   .callback = std::move(callback),
						   .streams = std::move(streams)};
	temp_cleanup.release();
	return session;
}

/** \brief Checked int64 product for timestamp arithmetic. */
std::int64_t checked_product(std::int64_t lhs, std::int64_t rhs) {
	if (lhs < 0 or rhs < 0 or (lhs != 0 and rhs > std::numeric_limits<std::int64_t>::max() / lhs))
		throw std::overflow_error{"Timestamp overflow"};
	return lhs * rhs;
}

void output_session::submit_sample(sample_ring &ring, DWORD stream_index, IMFSample &sample, mf_time sample_time,
								   mf_time sample_duration, std::int64_t ordinal) const {
	THROW_IF_FAILED(sample.SetSampleTime(sample_time.count()));
	THROW_IF_FAILED(sample.SetSampleDuration(sample_duration.count()));
	THROW_IF_FAILED(sink_writer->WriteSample(stream_index, &sample));
	ring.mark_submitted(ordinal);
}

bool output_session::write_video(const output_request &request, std::int32_t frame, acceleration acceleration_mode) {
	if (request.is_aborted())
		return false;

	request.report_video_progress(frame);

	const wil::com_ptr<IMFSample> sample{video_ring.acquire(*sink_writer, streams.video->index, request, frame, [&] {
		return make_media_buffer(*streams.video->input_media_type, video_duration);
	})};
	if (not sample)
		return false;

	wil::com_ptr<IMFMediaBuffer> buffer{};
	THROW_IF_FAILED(sample->GetBufferByIndex(0, std::out_ptr(buffer)));
	const byte_span yuy2{request.video_frame(frame)};
	frame_conversion::copy_frame({request.video_resolution.width, request.video_resolution.height}, *buffer, yuy2,
								 acceleration_mode == acceleration::hardware ? pixel_format::nv12 : pixel_format::yuy2);

	submit_sample(video_ring, streams.video->index, *sample,
				  mf_time{checked_product(video_duration.count(), frame)}, video_duration, frame);
	return true;
}

/**
 * \brief Fetches and writes one second of audio from sample \p sample_index.
 * \return False when the host reports an abort, or when no
 *         samples remain.
 */
bool output_session::write_audio(const output_request &request, std::int32_t sample_index, progress_reporting progress,
								 LOG_HANDLE &logger) {
	const media_stream &audio_stream{*streams.audio};
	if (request.is_aborted())
		return false;

	if (progress == progress_reporting::report)
		request.report_audio_progress(sample_index);

	const byte_span audio_data{request.audio_samples(sample_index)};
	if (audio_data.empty()) {
		// Empty is expected only at the end; anywhere else it leaves a
		// silent gap in the stream, which SendStreamTick exists for.
		logger.warn(
			&logger,
			std::format(L"Audio gap: no samples at {} of {}.", sample_index, request.audio_sample_count).data());
		return true;
	}

	const std::uint32_t block_alignment{get_pcm_block_alignment(request.audio_channels)};
	const std::int32_t expected_samples{std::min<std::int32_t>(gsl::narrow<std::int32_t>(request.audio_rate),
															   request.audio_sample_count - sample_index)};
	// The host may return more than asked for, and a trailing
	// partial frame has no whole sample in it. Keep at most the
	// expected whole samples: the excess is dropped, and the
	// final short chunk is written at its actual length below
	// (sample_duration follows actual_samples, not one second).
	const std::size_t actual_samples{
		std::min<std::size_t>(audio_data.size() / block_alignment, gsl::narrow<std::size_t>(expected_samples))};
	const byte_span audio_chunk{audio_data.first(actual_samples * block_alignment)};
	if (actual_samples < gsl::narrow<std::size_t>(expected_samples)) {
		logger.warn(&logger, std::format(L"Audio gap: {} of {} samples at {} of {}.", actual_samples, expected_samples,
										 sample_index, request.audio_sample_count)
								 .data());
	}

	const mf_time sample_duration{checked_product(mf_time_units_per_second, gsl::narrow<std::int64_t>(actual_samples)) /
								  request.audio_rate};
	const mf_time sample_time{checked_product(mf_time_units_per_second, sample_index) / request.audio_rate};

	const DWORD buffer_size{
		wil::safe_cast<DWORD>(request.audio_rate * get_pcm_block_alignment(request.audio_channels))};
	const wil::com_ptr<IMFSample> sample{
		audio_ring.acquire(*sink_writer, audio_stream.index, request, audio_submitted, [&] {
			return make_media_buffer(*audio_stream.input_media_type, mf_time{mf_time_units_per_second}, buffer_size);
		})};
	if (not sample)
		return false;

	wil::com_ptr<IMFMediaBuffer> buffer{};
	THROW_IF_FAILED(sample->GetBufferByIndex(0, std::out_ptr(buffer)));
	frame_conversion::copy_wave(*buffer, audio_chunk);

	submit_sample(audio_ring, audio_stream.index, *sample, sample_time, sample_duration, audio_submitted);
	++audio_submitted;
	return true;
}

void output_session::end_video_segment() { THROW_IF_FAILED(sink_writer->NotifyEndOfSegment(streams.video->index)); }

void output_session::end_audio_segment() { THROW_IF_FAILED(sink_writer->NotifyEndOfSegment(streams.audio->index)); }

HRESULT output_session::finalize() const {
	const HRESULT hr{sink_writer->Finalize()};
	if (FAILED(hr))
		return hr;

	// With a callback set, Finalize completes asynchronously.
	if (not callback->finalized.wait(wil::safe_cast<DWORD>(
			std::chrono::duration_cast<std::chrono::milliseconds>(finalize_wait_timeout).count())))
		return HRESULT_FROM_WIN32(WAIT_TIMEOUT);
	return callback->finalize_status.load();
}

void output_session::abort(LOG_HANDLE &logger) noexcept {
	try {
		logger.info(&logger, L"Aborting...");
		const HRESULT hr{finalize()};
		if (FAILED(hr)) {
			logger.error(&logger, std::format(L"Finalize failed. (0x{:08X})", std::bit_cast<std::uint32_t>(hr)).data());
		}
	} catch (...) {
		// abort() runs from a scope guard; it must not throw.
		try {
			logger.error(&logger, std::format(L"Finalize threw. (0x{:08X})",
											  std::bit_cast<std::uint32_t>(wil::ResultFromCaughtException()))
									  .data());
		} catch (...) {
		}
	}
	sink_writer.reset();
	byte_stream.reset();
}

/**
 * \brief Starts Media Foundation; the returned guard calls MFShutdown.
 */
[[nodiscard("MFShutdown() couldn't be called.")]]
inline wil::unique_call<decltype(&::MFShutdown), ::MFShutdown> MFStartup(DWORD flags = MFSTARTUP_FULL) {
	THROW_IF_FAILED(::MFStartup(MF_VERSION, flags));
	return {};
}

/**
 * \brief Logs the effective encoder settings for the run.
 */
void log_configuration(const output_request &request, const configure::output_configuration &configuration,
					   LOG_HANDLE &logger) {
	// Report the format this run actually encodes, not the stored
	// preference: ASF is always VC-1, audio-only runs have no video,
	// and an unknown extension is treated as .mp4.
	const std::wstring_view effective_format{not request.has_video or request.is_audio_extension ? L"none"
											 : request.is_asf									 ? L"VC-1"
											 : request.is_mp4 and configuration.prefers_hevc	 ? L"HEVC"
																								 : L"H.264"};
	logger.info(&logger, std::format(L"Video format: {}; Quality: {}; Audio bit rate: {}kbps; Acceleration: {}",
									 effective_format, configuration.video_quality.value,
									 audio_bit_rate_kbps(configuration.audio_bit_rate), configuration.is_accelerated)
							 .data());
}

} // namespace

/**
 * \brief Implementation of mfoutput::output_file; see the :core interface.
 */
bool output_file(const OUTPUT_INFO &output_info, const configure::output_configuration &configuration,
				 LOG_HANDLE &logger) noexcept {
	// Nothing may throw out of here: the caller is a noexcept plugin entry
	// point, and an escaping exception terminates AviUtl2 instead of
	// reporting a failed output.
	try {
		const output_request request{output_info};

		auto com_cleanup{wil::CoInitializeEx()};
		auto mf_cleanup{MFStartup()};

		// Fail before encoding when the existing output cannot be
		// replaced or its volume has no free space at all.
		{
			const DWORD output_attributes{GetFileAttributesW(request.savefile.c_str())};
			if (output_attributes != INVALID_FILE_ATTRIBUTES) {
				if (WI_IsFlagSet(output_attributes, FILE_ATTRIBUTE_DIRECTORY))
					throw std::runtime_error{"The output path is a directory."};
				if (WI_IsFlagSet(output_attributes, FILE_ATTRIBUTE_READONLY))
					throw std::runtime_error{"The output file is read-only."};
			}
			const std::filesystem::path output_directory{std::filesystem::path{request.savefile}.parent_path()};
			ULARGE_INTEGER free_bytes{};
			if (GetDiskFreeSpaceExW(output_directory.empty() ? L"." : output_directory.c_str(), &free_bytes, nullptr,
									nullptr) and
				free_bytes.QuadPart == 0)
				throw std::runtime_error{"No free space on the output volume."};
		}

		const std::filesystem::path staging_path{
			make_temp_path(std::filesystem::path{request.savefile}.parent_path(),
						   std::filesystem::path{request.savefile}.stem().wstring() + L".")};
		{
			// Exclusive creation: never truncate an existing file, and
			// fail before encoding when the output location is unwritable.
			const wil::unique_hfile staging_probe{CreateFileW(staging_path.c_str(), GENERIC_WRITE, 0, nullptr,
															  CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
			THROW_LAST_ERROR_IF_MSG(not staging_probe, "The output location is not writable.");
		}
		auto staging_cleanup{wil::scope_exit([&] {
			std::error_code remove_error{};
			std::filesystem::remove(staging_path, remove_error);
			if (remove_error) {
				try {
					logger.warn(&logger, std::format(L"Could not remove the staging file. ({})",
													 winrt::to_hstring(remove_error.message()))
											 .data());
				} catch (...) {
				}
			}
		})};

		output_session session{make_session(request, configuration, logger)};
		// Declared before deferred_abort so it runs after abort() has
		// finalized and released the sink writer and byte stream.
		auto temp_cleanup{wil::scope_exit([&] {
			std::error_code remove_error{};
			std::filesystem::remove(session.temp_path, remove_error);
			if (remove_error) {
				try {
					logger.warn(&logger, std::format(L"Could not remove the temporary file. ({})",
													 winrt::to_hstring(remove_error.message()))
											 .data());
				} catch (...) {
				}
			}
		})};
		auto deferred_abort{wil::scope_exit([&] { session.abort(logger); })};

		log_configuration(request, configuration, logger);

		request.set_buffer_size(video_buffer_frames, audio_buffer_seconds);

		if (session.streams.video.has_value()) {
			session.video_duration = get_average_time_per_frame(*session.streams.video->input_media_type);
			logger.info(&logger, L"Video stream found.");
		}
		if (session.streams.audio.has_value())
			logger.info(&logger, L"Audio stream found.");

		// Interleave by timestamp. Sending all video and then all audio
		// forces the muxer to buffer one stream while waiting for the other.
		std::int32_t frame{0};
		std::int32_t sample{0};
		bool video_ended{false};
		bool audio_ended{false};
		while ((session.streams.video.has_value() and frame < request.frame_count) or
			   (session.streams.audio.has_value() and sample < request.audio_sample_count)) {
			if (session.streams.video.has_value() and frame >= request.frame_count and not video_ended) {
				session.end_video_segment();
				video_ended = true;
			}
			if (session.streams.audio.has_value() and sample >= request.audio_sample_count and not audio_ended) {
				session.end_audio_segment();
				audio_ended = true;
			}

			const bool take_video{[&] {
				if (not session.streams.audio.has_value() or sample >= request.audio_sample_count)
					return true;
				if (not session.streams.video.has_value() or frame >= request.frame_count)
					return false;
				const mf_time video_time{session.video_duration * frame};
				const mf_time audio_time{mf_time_units_per_second * sample / request.audio_rate};
				return video_time <= audio_time;
			}()};

			if (take_video and session.streams.video.has_value()) {
				if (not session.write_video(request, frame, to_acceleration(configuration.is_accelerated)))
					return false;
				++frame;
			} else if (session.streams.audio.has_value()) {
				if (not session.write_audio(request, sample,
											session.streams.video.has_value() ? progress_reporting::suppress
																			  : progress_reporting::report,
											logger))
					return false;
				sample += gsl::narrow<std::int32_t>(request.audio_rate);
			}
		}

		logger.info(&logger, L"Finalizing. It may take a while...");
		const HRESULT finalize_hr{session.finalize()};
		deferred_abort.release();
		if (FAILED(finalize_hr)) {
			logger.error(&logger,
						 std::format(L"Finalize failed. (0x{:08X})", std::bit_cast<std::uint32_t>(finalize_hr)).data());
			return false;
		}
		const HRESULT stream_hr{session.callback->stream_error.load()};
		if (FAILED(stream_hr)) {
			logger.error(
				&logger,
				std::format(L"Stream error during output. (0x{:08X})", std::bit_cast<std::uint32_t>(stream_hr)).data());
			return false;
		}
		session.sink_writer.reset();
		session.byte_stream.reset();

		if (request.is_mp4) {
			bool relocated{false};
			try {
				relocated = mp4_fast_start::relocate_moov_before_mdat(session.temp_path);
			} catch (...) {
				logger.warn(&logger, std::format(L"Fast start relocation threw. (0x{:08X})",
												 std::bit_cast<std::uint32_t>(wil::ResultFromCaughtException()))
										 .data());
				relocated = false;
			}
			if (relocated) {
				logger.info(&logger, L"Moved moov before mdat for fast start.");
			} else {
				// The file itself is complete; it just is not fast-start.
				logger.warn(&logger, L"Could not move moov before mdat; the file is not fast-start.");
			}
		}
		std::filesystem::copy_file(session.temp_path, staging_path, std::filesystem::copy_options::overwrite_existing);
		{
			// Flush the copied contents before the rename, so the
			// write-through move cannot publish a name whose data is
			// still only in cache.
			const wil::unique_hfile staging_file{CreateFileW(staging_path.c_str(), GENERIC_WRITE, 0, nullptr,
															 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
			THROW_LAST_ERROR_IF(not staging_file.is_valid());
			THROW_IF_WIN32_BOOL_FALSE(FlushFileBuffers(staging_file.get()));
		}
		THROW_IF_WIN32_BOOL_FALSE(MoveFileExW(staging_path.c_str(), request.savefile.c_str(),
											  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH));
		staging_cleanup.release();
		return true;
	} catch (const wil::ResultException &failed) {
		try {
			// The failure log string carries the error code and the
			// throw location; read it wide instead of through what(),
			// which converts it to the ANSI code page.
			std::array<WCHAR, 2048> message{};
			wil::GetFailureLogString(message.data(), message.size(), failed.GetFailureInfo());
			logger.error(&logger, message.data());
		} catch (...) {
		}
		return false;
	} catch (const std::exception &failed) {
		try {
			logger.error(&logger, winrt::to_hstring(failed.what()).c_str());
		} catch (...) {
		}
		return false;
	} catch (...) {
		try {
			logger.error(&logger, std::format(L"An unexpected error occurred. (0x{:08X})",
											  std::bit_cast<std::uint32_t>(wil::ResultFromCaughtException()))
									  .data());
		} catch (...) {
		}
		return false;
	}
}

} // namespace mfoutput
