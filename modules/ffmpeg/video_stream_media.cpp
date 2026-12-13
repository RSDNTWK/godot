#include "video_stream_media.h"

#include "ffmpeg_file_io.h"
#include "ffmpeg_hardware_lifetime.h"
#include "ffmpeg_keyframe_seek_hint.h"
#include "ffmpeg_media_metadata.h"
#include "ffmpeg_packed_frame.h"

#include "core/error/error_macros.h"
#include "core/io/file_access.h"
#include "core/io/resource_importer.h"
#include "core/object/class_db.h"
#include "core/os/memory.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#ifdef MODULE_MEDIA_STREAM_ENABLED
#include "ffmpeg_async_playback.h"
#include "ffmpeg_packet_reader.h"
#endif
#include "scene/resources/image_texture.h"
#include "servers/audio/audio_server.h"

#include <cstring>

#ifdef ANDROID_ENABLED
#include "ffmpeg_seek_profile.h"
#define FFMPEG_SEEK_SESSION(m_target) FFmpegSeekProfileSession seek_profile_session(seek_profile, seek_profile_reports, network_cancel != nullptr, m_target, stream_error, codec && codec->codec ? codec->codec->name : "", hardware_decoding)
#define FFMPEG_SEEK_SCOPE(m_stage) FFmpegSeekProfile::Scope seek_scope_##m_stage(seek_profile, FFmpegSeekProfile::m_stage)
#else
#define FFMPEG_SEEK_SESSION(m_target)
#define FFMPEG_SEEK_SCOPE(m_stage)
#endif

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#if (defined(ANDROID_ENABLED) && defined(__arm__)) || defined(FFMPEG_TESTS_ENABLED)
#include "ffmpeg_frame_converter.h"
#define FFMPEG_FRAME_CONVERTER_AVAILABLE
#endif

#if defined(ANDROID_ENABLED) && defined(__arm__)
#include "ffmpeg_frame_scaler.h"
#include "ffmpeg_video_timing.h"
#define FFMPEG_TIMING_SCOPE(m_stage) FFmpegVideoTiming::Scope timing_##m_stage(video_timing, FFmpegVideoTiming::m_stage)
#else
#define FFMPEG_TIMING_SCOPE(m_stage)
#endif

#ifdef FFMPEG_TESTS_ENABLED
void ffmpeg_test_audio_seek_gate(const Ref<AudioStreamPlayback> &p_playback, void (*p_callback)(void *), void *p_userdata);
#endif

class VideoStreamPlaybackFFmpeg : public VideoStreamPlayback {
	GDCLASS(VideoStreamPlaybackFFmpeg, VideoStreamPlayback);

	FFmpegFileIO file_io;
	AVFormatContext *format = nullptr;
	AVCodecParameters *video_parameters = nullptr;
	AVRational video_time_base = { 0, 1 };
	FFmpegKeyframeSeekHint keyframe_seek_hint;
	int64_t input_start_time = AV_NOPTS_VALUE;
	bool live_hls = false;
#ifdef MODULE_MEDIA_STREAM_ENABLED
	FFmpegPacketReader packet_reader;
#endif
	AVCodecContext *codec = nullptr;
	AVPacket *packet = nullptr;
	AVFrame *frame = nullptr;
	AVFrame *queued_frame = nullptr;
	AVFrame *presentation_frame = nullptr;
	AVFrame *late_frame = nullptr;
	AVFrame *software_frame = nullptr;
	AVFrame *rgba_frame = nullptr;
#ifdef FFMPEG_FRAME_CONVERTER_AVAILABLE
	FFmpegFrameConverter frame_converter;
	AVFrame *deferred_conversion_frame = nullptr;
	double deferred_conversion_position = 0.0;
	bool conversion_eof = false;
#if defined(ANDROID_ENABLED) && defined(__arm__)
	bool use_conversion_worker = true;
#else
	bool use_conversion_worker = false;
#endif
#endif
	AVBufferRef *hardware_device = nullptr;
	SwsContext *scale = nullptr;
#if defined(ANDROID_ENABLED) && defined(__arm__)
	FFmpegFrameScaler threaded_scale{ MIN(2, MAX(1, OS::get_singleton()->get_processor_count())) };
	FFmpegVideoTiming video_timing;
#endif
	int video_stream = -1;
	bool playing = false;
	bool paused = false;
	double position = 0.0;
	double decoded_position = 0.0;
	double late_frame_position = 0.0;
	int late_frame_skips = 0;
	double length = 0.0;
	Dictionary stream_metadata;
	double playback_clock = 0.0;
	double audio_frames_due = 0.0;
	bool audio_prefill_started = false;
	bool parallel_audio_preparation = false;
#ifdef ANDROID_ENABLED
	FFmpegSeekProfile *seek_profile = nullptr;
	uint64_t seek_profile_reports = 0;
#endif
	uint64_t parallel_seek_count = 0;
	uint64_t seek_read_ahead_count = 0;
	bool seek_read_ahead_active = false;
#if defined(ANDROID_ENABLED) && defined(__arm__)
	bool use_parallel_seek = true;
#else
	bool use_parallel_seek = false;
#endif
	struct AudioSeekTask {
		Ref<AudioStreamPlayback> playback;
		double position = 0.0;
		bool start = false;
		uint64_t elapsed_usec = 0;
		static void run(void *p_userdata) {
			AudioSeekTask *self = static_cast<AudioSeekTask *>(p_userdata);
			const uint64_t began = OS::get_singleton()->get_ticks_usec();
			if (self->start) {
				self->playback->start_playback(self->position);
			} else {
				self->playback->seek(self->position);
			}
			self->elapsed_usec = OS::get_singleton()->get_ticks_usec() - began;
		}
	};
#ifdef FFMPEG_TESTS_ENABLED
	bool test_android_seek_optimizations = false;
	bool test_prefer_warm_seek = false;
	bool test_seek_read_ahead = false;
	bool test_seek_read_ahead_start_failure = false;
	void (*test_seek_read_ahead_started)(void *) = nullptr;
	void *test_seek_read_ahead_userdata = nullptr;
	void (*test_video_seek_prepared)(void *) = nullptr;
	void *test_video_seek_userdata = nullptr;
#endif
	double audio_position = 0.0;
	bool audio_clock_available = false;
	AudioPlaybackPositionCallback audio_clock_callback = nullptr;
	void *audio_clock_userdata = nullptr;
	bool seek_preroll = false;
	double seek_target = 0.0;
	uint64_t forward_seek_count = 0;
	uint64_t indexed_seek_count = 0;
	bool live_start_prepared = false;
	bool preparing_live_start = false;
	Vector<float> pending_audio;
	int pending_audio_offset = 0;
	bool packet_pending = false;
	bool packet_waiting = false;
	int64_t last_packet_dts = AV_NOPTS_VALUE;
	bool demux_eof = false;
	bool decoder_draining = false;
	bool hardware_decoding = false;
	uint64_t presented_frames = 0;
	bool async_frames = false;
	bool frame_queue_full = false;
	double decode_ahead_seconds = 0.05;
	Ref<Image> decoded_image;
	bool waiting_for_keyframe = false;
#ifdef DEV_ENABLED
	struct DebugStage {
		uint64_t usec = 0;
		uint64_t maximum_usec = 0;
		uint64_t calls = 0;
		Dictionary snapshot() const {
			Dictionary value;
			value["usec"] = int64_t(usec);
			value["maximum_usec"] = int64_t(maximum_usec);
			value["calls"] = int64_t(calls);
			return value;
		}
	};
	struct DebugMeasure {
		DebugStage &stage;
		uint64_t started = OS::get_singleton()->get_ticks_usec();
		bool running = true;
		explicit DebugMeasure(DebugStage &p_stage) : stage(p_stage) {}
		void stop() {
			if (running) {
				const uint64_t elapsed = OS::get_singleton()->get_ticks_usec() - started;
				stage.usec += elapsed;
				stage.maximum_usec = MAX(stage.maximum_usec, elapsed);
				stage.calls++;
				running = false;
			}
		}
		~DebugMeasure() { stop(); }
	};
	DebugStage debug_update_time, debug_audio_time, debug_receive_time, debug_send_time, debug_transfer_time, debug_convert_time, debug_texture_time;
	bool test_hardware_failure = false;
	int test_delay_above_height = 0;
	uint64_t test_video_delay_usec = 0;
	int64_t debug_negative_frames = 0;
	int64_t debug_decoded_frames = 0;
	int64_t debug_late_discards = 0;
	double debug_first_presented_position = -1.0;
#endif
	Ref<ImageTexture> texture;
	Ref<AudioStreamPlayback> audio_playback;
	Dictionary network_headers;
	const SafeFlag *network_cancel = nullptr;
	double timestamp_origin = 0.0;
	Error stream_error = OK;
	String stream_error_message;

	static bool _valid_remote_video_size(int p_width, int p_height) {
		return p_width > 0 && p_height > 0 && int64_t(p_width) * p_height <= 16777216;
	}

	bool _open_failed(String *r_error, const String &p_message) {
		if (r_error) {
			*r_error = p_message;
			const String transport_error = file_io.get_error_message();
			if (!transport_error.is_empty()) {
				*r_error += " " + transport_error;
			}
		}
		close();
		return false;
	}

	bool _audio_is_active() const {
		if (audio_playback.is_null()) {
			return false;
		}
		if (audio_playback->is_playing()) {
			return true;
		}
		// Prefetch can reach decoder EOF before the frontend consumes its tail.
		// Use the cached consumed clock here: this property can be queried while
		// the outer command mutex is held, so it must not call back into it.
		return audio_prefill_started && audio_clock_available &&
				audio_position + 1.0 / AudioServer::get_singleton()->get_mix_rate() < audio_playback->get_playback_position();
	}

	double _get_target_clock() const {
		if (network_cancel && !seek_preroll && !parallel_audio_preparation && _audio_is_active()) {
			const double current = audio_clock_callback ? audio_clock_callback(audio_clock_userdata) : (audio_clock_available ? audio_position : -1.0);
			if (Math::is_finite(current) && current >= 0.0) {
				return current;
			}
		}
		return playback_clock - (audio_playback.is_valid() ? audio_frames_due / AudioServer::get_singleton()->get_mix_rate() : 0.0);
	}

	static bool _is_hardware_format(AVPixelFormat p_format) {
		const AVPixFmtDescriptor *descriptor = av_pix_fmt_desc_get(p_format);
		return descriptor && (descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL);
	}

	static AVPixelFormat _get_software_format(AVCodecContext *, const AVPixelFormat *p_formats) {
		for (const AVPixelFormat *format = p_formats; *format != AV_PIX_FMT_NONE; format++) {
			if (!_is_hardware_format(*format)) {
				return *format;
			}
		}
		return AV_PIX_FMT_NONE;
	}

	bool _open_decoder(const AVCodec *p_decoder, AVBufferRef *p_device, bool p_hardware, bool p_try_operating_hint = true) {
		if (!p_decoder) {
			return false;
		}
		AVCodecContext *candidate = avcodec_alloc_context3(p_decoder);
		if (!candidate) {
			return false;
		}
		if (avcodec_parameters_to_context(candidate, video_parameters) < 0) {
			avcodec_free_context(&candidate);
			return false;
		}
		candidate->pkt_timebase = video_time_base;
		if (network_cancel) {
			// Enforce the remote pixel limit in the decoder before it allocates
			// frames, including dimensions learned from later stream headers.
			candidate->max_pixels = 16777216;
		}
		candidate->get_format = p_device ? _get_format : (p_hardware ? avcodec_default_get_format : _get_software_format);
#if defined(WEB_ENABLED) && !defined(THREADS_ENABLED)
		candidate->thread_count = 1;
#endif
		if (p_device) {
			// Finite async catch-up can retain one final skipped image in
			// addition to current, queued and presentation references.
			candidate->extra_hw_frames = network_cancel && async_frames && !live_hls ? 4 : 3;
			candidate->hw_device_ctx = av_buffer_ref(p_device);
			if (!candidate->hw_device_ctx) {
				avcodec_free_context(&candidate);
				return false;
			}
		}
		int operating_hint = 0;
#if defined(ANDROID_ENABLED) && (defined(__arm__) || defined(__aarch64__))
		if (p_try_operating_hint && p_hardware && network_cancel && async_frames && format && format->duration > 0 &&
				!String(format->iformat->name).contains("hls") && String(p_decoder->name).ends_with("_mediacodec") &&
				candidate->width > 0 && candidate->width <= 1920 && candidate->height > 0 && candidate->height <= 1080) {
			const double source_rate = av_q2d(av_guess_frame_rate(format, format->streams[video_stream], nullptr));
			if (Math::is_finite(source_rate) && source_rate > 0.0 && source_rate <= 60.0 &&
					av_opt_set_int(candidate, "operating_rate", 120, AV_OPT_SEARCH_CHILDREN) >= 0) {
				// Resource-planning hint for bounded preroll/catch-up work. Source
				// frame rate, presentation clock and output quality stay unchanged.
				operating_hint = 120;
			}
		}
#endif
		if (avcodec_open2(candidate, p_decoder, nullptr) < 0) {
			avcodec_free_context(&candidate);
			if (operating_hint > 0 && p_try_operating_hint) {
				print_verbose("FFmpeg: MediaCodec rejected the operating-rate hint; retrying hardware defaults.");
				return _open_decoder(p_decoder, p_device, p_hardware, false);
			}
			return false;
		}
		if (operating_hint > 0) {
			print_verbose(vformat("FFmpeg: MediaCodec operating-rate resource hint %d configured for '%s'.", operating_hint, p_decoder->name));
		}
		codec = candidate;
		hardware_decoding = p_hardware;
		print_verbose(vformat("FFmpeg: opened %s decoder '%s'.", p_hardware ? "hardware" : "software", p_decoder->name));
		return true;
	}

	bool _open_software_decoder() {
		const AVCodecID id = video_parameters->codec_id;
		// FFmpeg's native AV1 decoder has no CPU reconstruction backend.
		const AVCodec *decoder = id == AV_CODEC_ID_AV1 ? avcodec_find_decoder_by_name("libdav1d") : avcodec_find_decoder(id);
		if (decoder && !(decoder->capabilities & (AV_CODEC_CAP_HARDWARE | AV_CODEC_CAP_HYBRID))) {
			return _open_decoder(decoder, nullptr, false);
		}
		return false;
	}

	bool _try_open_hardware_decoder() {
#if defined(WINDOWS_ENABLED) || defined(ANDROID_ENABLED) || defined(LINUXBSD_ENABLED) || defined(MACOS_ENABLED) || defined(APPLE_EMBEDDED_ENABLED)
		const AVHWDeviceType device_types[] = {
#if defined(WINDOWS_ENABLED)
			// Prefer the established backends with CPU frame readback. D3D12's
			// reference-only path has failed on sustained H.264 live streams;
			// retain it as a final option rather than selecting it first.
			AV_HWDEVICE_TYPE_D3D11VA,
			AV_HWDEVICE_TYPE_DXVA2,
			AV_HWDEVICE_TYPE_CUDA,
			AV_HWDEVICE_TYPE_QSV,
			AV_HWDEVICE_TYPE_AMF,
			AV_HWDEVICE_TYPE_VULKAN,
			AV_HWDEVICE_TYPE_D3D12VA,
#elif defined(ANDROID_ENABLED)
			AV_HWDEVICE_TYPE_MEDIACODEC,
#elif defined(LINUXBSD_ENABLED)
			AV_HWDEVICE_TYPE_CUDA,
			AV_HWDEVICE_TYPE_QSV,
			AV_HWDEVICE_TYPE_VAAPI,
			AV_HWDEVICE_TYPE_VULKAN,
			AV_HWDEVICE_TYPE_AMF,
			AV_HWDEVICE_TYPE_VDPAU,
#elif defined(MACOS_ENABLED) || defined(APPLE_EMBEDDED_ENABLED)
			AV_HWDEVICE_TYPE_VIDEOTOOLBOX,
#endif
		};

		const AVCodecID id = video_parameters->codec_id;
		for (AVHWDeviceType device_type : device_types) {
			void *iterator = nullptr;
			const AVCodec *decoder = nullptr;
			while ((decoder = av_codec_iterate(&iterator))) {
				if (!av_codec_is_decoder(decoder) || decoder->id != id) {
					continue;
				}
				for (int index = 0; const AVCodecHWConfig *config = avcodec_get_hw_config(decoder, index); index++) {
					if (config->device_type != device_type || !(config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) {
						continue;
					}
					// MediaCodec without a Surface returns CPU-readable buffers.
					// Its opaque Surface frames cannot be transferred with FFmpeg.
					if (device_type == AV_HWDEVICE_TYPE_MEDIACODEC) {
						if (_open_decoder(decoder, nullptr, true)) {
							return true;
						}
						break;
					}
					AVBufferRef *device = nullptr;
					const int device_error = av_hwdevice_ctx_create(&device, device_type, nullptr, nullptr, 0);
					ffmpeg_retain_wsl_d3d12_driver();
					if (device_error >= 0 && _open_decoder(decoder, device, true)) {
						hardware_device = device;
						return true;
					}
					av_buffer_unref(&device);
					break;
				}
			}
		}
#endif
		return false;
	}

	static AVPixelFormat _get_format(AVCodecContext *p_codec, const AVPixelFormat *p_formats) {
		AVHWDeviceType device_type = AV_HWDEVICE_TYPE_NONE;
		if (p_codec->hw_device_ctx) {
			AVHWDeviceContext *device = reinterpret_cast<AVHWDeviceContext *>(p_codec->hw_device_ctx->data);
			device_type = device->type;
		}
		for (int index = 0; const AVCodecHWConfig *config = avcodec_get_hw_config(p_codec->codec, index); index++) {
			if (config->device_type != device_type) {
				continue;
			}
			for (const AVPixelFormat *format = p_formats; *format != AV_PIX_FMT_NONE; format++) {
				if (*format == config->pix_fmt) {
					return *format;
				}
			}
		}
		return AV_PIX_FMT_NONE;
	}

	bool _fallback_to_software(const char *p_reason) {
		if (!hardware_decoding) {
			return false;
		}
		hardware_decoding = false;
#ifdef FFMPEG_FRAME_CONVERTER_AVAILABLE
		frame_converter.clear();
		if (deferred_conversion_frame) {
			av_frame_unref(deferred_conversion_frame);
		}
		conversion_eof = false;
#endif
		keyframe_seek_hint.clear();
		print_verbose(vformat("FFmpeg: %s; falling back to software at %.3f seconds.", p_reason, position));
		av_frame_unref(frame);
		av_frame_unref(queued_frame);
		av_frame_unref(presentation_frame);
		av_frame_unref(late_frame);
		late_frame_skips = 0;
		av_frame_unref(software_frame);
		av_packet_unref(packet);
		avcodec_free_context(&codec);
		av_buffer_unref(&hardware_device);
		if (!_open_software_decoder()) {
			return false;
		}
		const AVRational time_base = video_time_base;
#ifdef MODULE_MEDIA_STREAM_ENABLED
		if (seek_read_ahead_active) {
			// Preroll must still recover the requested poster from its preceding
			// keyframe. Join the early producer before the fallback seeks again.
			packet_reader.stop(false);
			packet_reader.reset();
			format->pb->error = 0;
			format->pb->eof_reached = 0;
			seek_read_ahead_active = false;
		}
#endif
		if (live_hls
#ifdef MODULE_MEDIA_STREAM_ENABLED
				|| packet_reader.is_started()
#endif
		) {
			// A live playlist may no longer contain our last presented frame,
			// and a packet producer owns all format reads until it is stopped.
			// Continue the existing demuxer at its next independent frame;
			// never reset the paired audio cursor or shared source-PTS origin.
			waiting_for_keyframe = true;
		} else if (av_seek_frame(format, video_stream, int64_t((position + timestamp_origin) / av_q2d(time_base)), AVSEEK_FLAG_BACKWARD) < 0) {
			if (!network_cancel) {
				return false;
			}
			waiting_for_keyframe = true;
		} else {
			waiting_for_keyframe = false;
			last_packet_dts = AV_NOPTS_VALUE;
		}
		// Re-decode the preceding keyframe without resetting the audio cursor,
		// accepted samples, or playback clock. Catch-up discards stale frames.
		packet_pending = false;
		demux_eof = false;
		decoder_draining = false;
		return true;
	}

	void _mix_audio(double p_delta) {
		if (parallel_audio_preparation || !audio_playback.is_valid() || !mix_callback) {
			return;
		}
		audio_frames_due += MAX(p_delta, 0.0) * AudioServer::get_singleton()->get_mix_rate();
		if (network_cancel && async_frames && !live_hls && length > 0.0 && !audio_prefill_started) {
			// Producing only elapsed worker time leaves the frontend with no
			// reserve for a slow video frame. Seed a bounded amount of real PCM;
			// the consumed-sample callback still owns the presentation clock.
			audio_frames_due += AudioServer::get_singleton()->get_mix_rate() * 0.2;
			audio_prefill_started = true;
		}
		if (live_hls || (network_cancel && async_frames && length > 0.0)) {
			// Rejected PCM remains queued. Retain at most one second of
			// production credit instead of accumulating stalled wall time.
			audio_frames_due = MIN(audio_frames_due, double(AudioServer::get_singleton()->get_mix_rate()));
		}
		// Preserve rejected samples and fractional durations; bound work after stalls.
		for (int batch = 0; batch < 16; batch++) {
			if (pending_audio_offset < pending_audio.size() / 2) {
				const int remaining = pending_audio.size() / 2 - pending_audio_offset;
				const int accepted = mix_callback(mix_udata, pending_audio.ptr() + pending_audio_offset * 2, remaining);
				pending_audio_offset += accepted;
				audio_frames_due -= accepted;
				if (accepted < remaining) {
					return;
				}
			}
			pending_audio.clear();
			pending_audio_offset = 0;
			const int mix_frames = int(MIN(audio_frames_due, 1024.0));
			if (mix_frames <= 0) {
				return;
			}
			Vector<AudioFrame> samples;
			samples.resize(mix_frames);
			const int mixed = audio_playback->mix(samples.ptrw(), 1.0, mix_frames);
			if (mixed <= 0) {
				if (network_cancel && int(audio_playback->get_parameter(SNAME("stream_error"))) != OK) {
					stream_error = ERR_CONNECTION_ERROR;
					stream_error_message = audio_playback->get_parameter(SNAME("_ffmpeg_error_message"));
					playing = false;
				}
				// Retry only the outstanding source samples after a temporary
				// packet underrun, without accumulating the stalled wall time.
				if (!network_cancel || !bool(audio_playback->get_parameter(SNAME("_ffmpeg_packet_waiting")))) {
					audio_frames_due = 0.0;
				}
				return;
			}
			pending_audio.resize(mixed * 2);
			float *pcm = pending_audio.ptrw();
			for (int i = 0; i < mixed; i++) {
				pcm[i * 2] = samples[i].left;
				pcm[i * 2 + 1] = samples[i].right;
			}
		}
	}
	void close() {
#ifdef FFMPEG_FRAME_CONVERTER_AVAILABLE
		frame_converter.stop();
		av_frame_free(&deferred_conversion_frame);
		conversion_eof = false;
#endif
#if defined(ANDROID_ENABLED) && defined(__arm__)
		video_timing.finish();
#endif
		keyframe_seek_hint.clear();
#ifdef MODULE_MEDIA_STREAM_ENABLED
		packet_reader.stop();
#endif
		if (scale) {
			sws_freeContext(scale);
			scale = nullptr;
		}
#if defined(ANDROID_ENABLED) && defined(__arm__)
		threaded_scale.reset();
#endif
		if (codec) {
			avcodec_free_context(&codec);
		}
		if (format) {
			avformat_close_input(&format);
		}
		avcodec_parameters_free(&video_parameters);
		file_io.close();
		if (packet) {
			av_packet_free(&packet);
		}
		if (frame) {
			av_frame_free(&frame);
		}
		if (queued_frame) {
			av_frame_free(&queued_frame);
		}
		if (presentation_frame) {
			av_frame_free(&presentation_frame);
		}
		if (late_frame) {
			av_frame_free(&late_frame);
		}
		if (software_frame) {
			av_frame_free(&software_frame);
		}
		if (rgba_frame) {
			av_frame_free(&rgba_frame);
		}
		if (hardware_device) {
			av_buffer_unref(&hardware_device);
		}
		video_stream = -1;
		video_time_base = { 0, 1 };
		input_start_time = AV_NOPTS_VALUE;
		live_hls = false;
		playing = false;
		playback_clock = 0.0;
		decoded_position = 0.0;
		late_frame_position = 0.0;
		late_frame_skips = 0;
		audio_frames_due = 0.0;
		audio_prefill_started = false;
		pending_audio.clear();
		pending_audio_offset = 0;
		packet_pending = false;
		packet_waiting = false;
		seek_read_ahead_active = false;
		last_packet_dts = AV_NOPTS_VALUE;
		demux_eof = false;
		decoder_draining = false;
		hardware_decoding = false;
		waiting_for_keyframe = false;
		live_start_prepared = false;
		preparing_live_start = false;
		audio_playback.unref();
	}

public:
	~VideoStreamPlaybackFFmpeg() override { close(); }
	Dictionary get_stream_metadata() const override { return stream_metadata.duplicate(); }
	void use_async_frames() { async_frames = true; }
	bool _set(const StringName &p_name, const Variant &p_value) {
#ifdef FFMPEG_TESTS_ENABLED
		if (p_name == SNAME("_ffmpeg_test_android_seek_optimizations")) {
			test_android_seek_optimizations = p_value;
			return true;
		}
		if (p_name == SNAME("_ffmpeg_test_seek_read_ahead")) {
			test_seek_read_ahead = p_value;
			return true;
		}
		if (p_name == SNAME("_ffmpeg_test_seek_read_ahead_start_failure")) {
			test_seek_read_ahead_start_failure = p_value;
			return true;
		}
		if (p_name == SNAME("_ffmpeg_test_warm_seek")) {
			test_prefer_warm_seek = p_value;
			return true;
		}
		if (p_name == SNAME("_ffmpeg_test_parallel_seek")) {
			use_parallel_seek = p_value;
			return true;
		}
		if (p_name == SNAME("_ffmpeg_test_conversion_worker")) {
			use_conversion_worker = p_value;
			return true;
		}
#endif
		if (p_name == SNAME("_ffmpeg_frame_queue_full")) {
			frame_queue_full = p_value;
			return true;
		}
		return false;
	}

	bool _get(const StringName &p_name, Variant &r_result) const {
		if (p_name == SNAME("_ffmpeg_async_frames")) {
			r_result = async_frames;
			return true;
		}
		if (p_name == SNAME("_ffmpeg_forward_seek_count")) {
			r_result = int64_t(forward_seek_count);
			return true;
		}
		if (p_name == SNAME("_ffmpeg_indexed_seek_count")) {
			r_result = int64_t(indexed_seek_count);
			return true;
		}
		if (p_name == SNAME("_ffmpeg_parallel_seek_count")) {
			r_result = int64_t(parallel_seek_count);
			return true;
		}
		if (p_name == SNAME("_ffmpeg_seek_read_ahead_count")) {
			r_result = int64_t(seek_read_ahead_count);
			return true;
		}
		if (p_name == SNAME("_ffmpeg_cpu_frame")) {
			r_result = decoded_image;
			return true;
		}
#ifdef FFMPEG_FRAME_CONVERTER_AVAILABLE
		if (p_name == SNAME("_ffmpeg_conversion_outstanding")) {
			r_result = frame_converter.outstanding();
			return true;
		}
#endif
		if (p_name == SNAME("_ffmpeg_audio_active")) {
			r_result = _audio_is_active();
			return true;
		}
		if (p_name == SNAME("_ffmpeg_metadata")) {
			r_result = stream_metadata.duplicate();
			return true;
		}
#ifdef DEV_ENABLED
		if (p_name == SNAME("_ffmpeg_debug_state")) {
			Dictionary state;
			state["position"] = position;
			state["target_clock"] = _get_target_clock();
			state["playback_clock"] = playback_clock;
			state["origin"] = timestamp_origin;
			state["last_decoded_position"] = decoded_position;
			state["decoded_frames"] = debug_decoded_frames;
			state["uploaded_frames"] = async_frames ? int64_t(0) : int64_t(presented_frames);
			state["converted_frames"] = int64_t(presented_frames);
			state["cpu_frame_queue"] = async_frames;
			state["late_discards"] = debug_late_discards;
			state["first_uploaded_position"] = debug_first_presented_position;
			state["hardware_decoding"] = hardware_decoding;
#if defined(ANDROID_ENABLED) && defined(__arm__)
			state["conversion_threads"] = threaded_scale.get_threads();
#endif
			state["codec"] = codec && codec->codec ? String(codec->codec->name) : String();
			Dictionary stages;
			stages["update"] = debug_update_time.snapshot();
			stages["audio"] = debug_audio_time.snapshot();
			stages["receive"] = debug_receive_time.snapshot();
			stages["send"] = debug_send_time.snapshot();
			stages["transfer"] = debug_transfer_time.snapshot();
			stages["convert"] = debug_convert_time.snapshot();
			stages["texture"] = debug_texture_time.snapshot();
			state["stages"] = stages;
			state["negative_frames"] = debug_negative_frames;
			state["playing"] = playing;
			state["audio_playing"] = audio_playback.is_valid() && audio_playback->is_playing();
			state["audio_due"] = audio_frames_due;
			state["waiting_for_keyframe"] = waiting_for_keyframe;
			state["packet_waiting"] = packet_waiting;
			state["packet_pending"] = packet_pending;
			state["demux_eof"] = demux_eof;
			state["decoder_draining"] = decoder_draining;
			state["queued_format"] = queued_frame ? queued_frame->format : -1;
			state["queued_pts"] = queued_frame ? queued_frame->best_effort_timestamp : AV_NOPTS_VALUE;
#ifdef MODULE_MEDIA_STREAM_ENABLED
			state["reader_terminal"] = packet_reader.get_terminal_error();
			state["reader_prefill"] = packet_reader.has_prefill();
#endif
			r_result = state;
			return true;
		}
#endif
		if (p_name == SNAME("stream_error")) {
			r_result = int(stream_error);
			return true;
		}
		if (p_name == SNAME("_ffmpeg_error_message")) {
			const String transport_error = file_io.get_error_message();
			r_result = stream_error_message + (transport_error.is_empty() ? String() : " " + transport_error);
			return true;
		}
		if (p_name == SNAME("_ffmpeg_video_lateness")) {
			r_result = MAX(0.0, _get_target_clock() - position);
			return true;
		}
		if (p_name == SNAME("_ffmpeg_presented_frames")) {
			r_result = int64_t(presented_frames);
			return true;
		}
		if (p_name == SNAME("_ffmpeg_audio_backlog")) {
			r_result = MAX(0.0, audio_frames_due / AudioServer::get_singleton()->get_mix_rate());
			return true;
		}
#ifdef MODULE_MEDIA_STREAM_ENABLED
		if (p_name == SNAME("_ffmpeg_live_hls")) {
			r_result = live_hls;
			return true;
		}
		if (p_name == SNAME("_ffmpeg_packet_waiting")) {
			r_result = packet_waiting || (audio_playback.is_valid() && bool(audio_playback->get_parameter(SNAME("_ffmpeg_packet_waiting"))));
			return true;
		}
		if (p_name == SNAME("_ffmpeg_presentable_position")) {
			double presentable = position;
			if (queued_frame && queued_frame->format >= 0 && queued_frame->best_effort_timestamp != AV_NOPTS_VALUE && format && video_stream >= 0) {
				const double queued_position = queued_frame->best_effort_timestamp * av_q2d(video_time_base) - timestamp_origin;
				if (Math::is_finite(queued_position)) {
					presentable = MAX(presentable, queued_position);
				}
			}
			r_result = presentable;
			return true;
		}
#endif
#if defined(DEV_ENABLED) && defined(MODULE_MEDIA_STREAM_ENABLED)
		if (p_name == SNAME("_ffmpeg_live_origin")) {
			Dictionary origins;
			origins["live_hls"] = live_hls;
			origins["video_source_origin"] = input_start_time != AV_NOPTS_VALUE ? Variant(double(input_start_time) / AV_TIME_BASE) : Variant();
			origins["video_clock_origin"] = timestamp_origin;
			origins["audio_source_origin"] = audio_playback.is_valid() ? audio_playback->get_parameter(SNAME("_ffmpeg_input_origin")) : Variant();
			origins["audio_clock_origin"] = audio_playback.is_valid() ? audio_playback->get_parameter(SNAME("_ffmpeg_remote_origin")) : Variant();
			origins["audio_live_hls"] = audio_playback.is_valid() && bool(audio_playback->get_parameter(SNAME("_ffmpeg_live_hls")));
			r_result = origins;
			return true;
		}
#endif
		return false;
	}

	bool open_file(const String &p_path, const Dictionary &p_headers = Dictionary(), const SafeFlag *p_cancel = nullptr, const String &p_audio_file = String(), const Dictionary &p_audio_headers = Dictionary(), String *r_error = nullptr, FFmpegDVRWindow *p_dvr = nullptr, bool p_allow_http = false) {
		close();
		if (r_error) {
			*r_error = String();
		}
		stream_error = OK;
		stream_error_message = String();
		network_headers = p_headers;
		network_cancel = p_cancel;
#ifdef MODULE_MEDIA_STREAM_ENABLED
		packet_reader.reset();
		file_io.set_remote_options(p_headers, p_cancel, packet_reader.get_stop_flag());
		file_io.set_allow_http(p_allow_http);
		file_io.set_dvr(Ref<FFmpegDVRWindow>(p_dvr), true);
#else
		file_io.set_remote_options(p_headers, p_cancel);
#endif
		const int format_error = file_io.open(&format, p_path);
		if (format_error < 0) {
			return _open_failed(r_error, vformat("Could not open the video media container (FFmpeg error %d).", format_error));
		}
		const int info_error = avformat_find_stream_info(format, nullptr);
		if (info_error < 0) {
			return _open_failed(r_error, vformat("Could not inspect the video streams (FFmpeg error %d).", info_error));
		}
		video_stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
		if (video_stream < 0) {
			return _open_failed(r_error, vformat("No decodable video stream was found (FFmpeg error %d).", video_stream));
		}
#ifdef MODULE_MEDIA_STREAM_ENABLED
		if (network_cancel && !_valid_remote_video_size(format->streams[video_stream]->codecpar->width, format->streams[video_stream]->codecpar->height)) {
			// A bounded master-playlist probe can leave some higher-ranked
			// renditions without dimensions. Prefer a known, bounded video
			// alternative instead of rejecting the entire playable input.
			int fallback_stream = -1;
			int64_t fallback_pixels = 0;
			for (unsigned int i = 0; i < format->nb_streams; i++) {
				const AVStream *stream = format->streams[i];
				const AVCodecParameters *parameters = stream->codecpar;
				if (parameters->codec_type != AVMEDIA_TYPE_VIDEO || (stream->disposition & AV_DISPOSITION_ATTACHED_PIC) || !_valid_remote_video_size(parameters->width, parameters->height) || !avcodec_find_decoder(parameters->codec_id)) {
					continue;
				}
				const int64_t pixels = int64_t(parameters->width) * parameters->height;
				if (pixels > fallback_pixels) {
					fallback_stream = int(i);
					fallback_pixels = pixels;
				}
			}
			if (fallback_stream >= 0) {
				video_stream = fallback_stream;
			}
		}
		if (network_cancel && format->iformat && String(format->iformat->name) == "hls") {
			// HLS uses stream discard flags to stop fetching unused variants.
			// Reading every rendition can starve the one we actually decode.
			for (unsigned int i = 0; i < format->nb_streams; i++) {
				format->streams[i]->discard = int(i) == video_stream ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
			}
		}
#endif
#ifdef MODULE_MEDIA_STREAM_ENABLED
		timestamp_origin = p_cancel && format->start_time != AV_NOPTS_VALUE ? double(format->start_time) / AV_TIME_BASE : 0.0;
#endif
		video_time_base = format->streams[video_stream]->time_base;
		input_start_time = format->start_time;
		live_hls = network_cancel && format->iformat && String(format->iformat->name) == "hls" && format->duration <= 0;
		video_parameters = avcodec_parameters_alloc();
		if (!video_parameters || avcodec_parameters_copy(video_parameters, format->streams[video_stream]->codecpar) < 0) {
			return _open_failed(r_error, "Could not copy the selected video stream parameters.");
		}
		const bool force_software = OS::get_singleton()->get_environment("GODOT_FFMPEG_FORCE_SOFTWARE") == "1";
#ifdef DEV_ENABLED
		test_hardware_failure = OS::get_singleton()->get_environment("GODOT_FFMPEG_TEST_HW_FAILURE") == "1";
		test_delay_above_height = OS::get_singleton()->get_environment("GODOT_FFMPEG_TEST_SLOW_VIDEO_ABOVE_HEIGHT").to_int();
		test_video_delay_usec = uint64_t(CLAMP(OS::get_singleton()->get_environment("GODOT_FFMPEG_TEST_VIDEO_DELAY_MSEC").to_int(), 0, 200)) * 1000;
#endif
		if ((force_software || !_try_open_hardware_decoder()) && !_open_software_decoder()) {
			return _open_failed(r_error, vformat("Could not open the video decoder for stream %d (codec %d).", video_stream, int(video_parameters->codec_id)));
		}
#ifdef MODULE_MEDIA_STREAM_ENABLED
		if (FFmpegFileIO::is_remote(p_path) && !_valid_remote_video_size(codec->width, codec->height)) {
			return _open_failed(r_error, vformat("Unsupported video dimensions %dx%d for stream %d (maximum %d pixels).", codec->width, codec->height, video_stream, 16777216));
		}
#endif
		packet = av_packet_alloc();
		frame = av_frame_alloc();
		queued_frame = av_frame_alloc();
		presentation_frame = av_frame_alloc();
		late_frame = av_frame_alloc();
		software_frame = av_frame_alloc();
		rgba_frame = av_frame_alloc();
		if (!packet || !frame || !queued_frame || !presentation_frame || !late_frame || !software_frame || !rgba_frame) {
			return _open_failed(r_error, vformat("Could not allocate the video playback frames (error %d).", int(ERR_OUT_OF_MEMORY)));
		}
		if (packet && frame && queued_frame) {
			Ref<Image> image = Image::create_empty(codec->width, codec->height, false, Image::FORMAT_RGBA8);
			texture = ImageTexture::create_from_image(image);
		}
#ifdef MODULE_MEDIA_STREAM_ENABLED
#ifdef DEV_ENABLED
		// Let the live-origin regression force the second input onto a later
		// playlist edge without delaying cancellation of the opening worker.
		if (live_hls) {
			const int delay_ms = CLAMP(OS::get_singleton()->get_environment("GODOT_FFMPEG_TEST_LIVE_AUDIO_DELAY_MSEC").to_int(), 0, 10000);
			const uint64_t delay_until = OS::get_singleton()->get_ticks_usec() + uint64_t(delay_ms) * 1000;
			while (OS::get_singleton()->get_ticks_usec() < delay_until) {
				if (network_cancel->is_set()) {
					return _open_failed(r_error, "Video opening was cancelled.");
				}
				OS::get_singleton()->delay_usec(10000);
			}
		}
#endif
#endif
		// Reuse the effective primary URL for muxed audio after redirects. Once
		// that input upgraded to HTTPS, paired audio cannot reopen via HTTP.
		const String effective_primary = file_io.get_remote_url();
		const String audio_source = p_audio_file.is_empty() ? (effective_primary.is_empty() ? p_path : effective_primary) : p_audio_file;
		String audio_error;
		audio_playback = ffmpeg_audio_playback_from_buffer(Vector<uint8_t>(), nullptr, audio_source, Ref<AudioStream>(), p_audio_file.is_empty() ? network_headers : p_audio_headers, network_cancel, nullptr, p_dvr, false, p_allow_http && file_io.is_http_transport(), &audio_error);
		if (!p_audio_file.is_empty() && audio_playback.is_null()) {
			return _open_failed(r_error, "Could not open the paired audio input. " + audio_error);
		}
#ifdef MODULE_MEDIA_STREAM_ENABLED
		if (p_dvr && bool(p_dvr->snapshot().get("available", false)) && (audio_playback.is_null() || !live_hls || !bool(audio_playback->get_parameter(SNAME("_ffmpeg_live_hls"))))) {
			return _open_failed(r_error, "Could not prepare the paired live inputs for YouTube DVR.");
		}
		if (live_hls && format->start_time != AV_NOPTS_VALUE && audio_playback.is_valid() && bool(audio_playback->get_parameter(SNAME("_ffmpeg_live_hls")))) {
			const Variant audio_origin = audio_playback->get_parameter(SNAME("_ffmpeg_remote_origin"));
			if (audio_origin.get_type() != Variant::NIL && Math::is_finite(double(audio_origin))) {
				const double original_origin = timestamp_origin;
				// Either input can start earlier. Prepare both at the later
				// source PTS before publishing readiness, rather than playing
				// old audio or waiting silently for an initial video frame.
				timestamp_origin = MAX(original_origin, double(audio_origin));
				if (p_dvr && bool(p_dvr->snapshot().get("available", false))) {
					const double selected = p_dvr->snapshot()["selected_utc"];
					const double video_start = file_io.get_dvr_input_start();
					const double audio_start = audio_playback->get_parameter(SNAME("_ffmpeg_dvr_input_start"));
					if (video_start < 0 || audio_start < 0) {
						return _open_failed(r_error, "The YouTube DVR inputs have no common advertised timeline.");
					}
					const double video_target = original_origin + selected - video_start;
					const double audio_target = double(audio_origin) + selected - audio_start;
					if (Math::abs(video_target - audio_target) > 0.15) {
						return _open_failed(r_error, "The YouTube DVR audio/video timestamps do not agree with their advertised timeline.");
					}
					timestamp_origin = MAX(video_target, audio_target);
				}
				if (timestamp_origin - original_origin > 30.0) {
					return _open_failed(r_error, vformat("Live video/audio source starts differ by %.6f seconds (maximum 30.0 seconds).", timestamp_origin - original_origin));
				}
				audio_playback->set_parameter(SNAME("_ffmpeg_live_origin"), timestamp_origin);
				if (int(audio_playback->get_parameter(SNAME("stream_error"))) != OK) {
					return _open_failed(r_error, vformat("Could not align live audio to the shared source clock (error %d; source gap %.6f seconds).", int(audio_playback->get_parameter(SNAME("stream_error"))), Math::abs(original_origin - double(audio_origin))));
				}
				seek_target = 0.0;
				seek_preroll = true;
				position = 0.0;
				playback_clock = 0.0;
				playing = true;
				paused = false;
				preparing_live_start = true;
				const uint64_t deadline = OS::get_singleton()->get_ticks_usec() + 30000000;
				while (seek_preroll && playing && stream_error == OK && !network_cancel->is_set() && OS::get_singleton()->get_ticks_usec() < deadline) {
					update(0.0);
				}
				const bool prepared = !seek_preroll && playing && stream_error == OK && !network_cancel->is_set();
				const bool stopped_during_preroll = !playing;
				preparing_live_start = false;
				playing = false;
				if (!prepared) {
					if (network_cancel->is_set()) {
						return _open_failed(r_error, "Live video opening was cancelled.");
					}
					if (stream_error != OK) {
						return _open_failed(r_error, stream_error_message.is_empty() ? vformat("Could not prepare the first live video frame (error %d).", int(stream_error)) : stream_error_message);
					}
					if (stopped_during_preroll) {
						return _open_failed(r_error, "The live video input ended before reaching the shared source clock.");
					}
					return _open_failed(r_error, "Timed out preparing live video at the shared source clock (30 seconds).");
				}
				live_start_prepared = true;
				print_verbose(vformat("FFmpeg: live HLS origins video %.6f, audio %.6f, shared %.6f.", original_origin, double(audio_origin), timestamp_origin));
			}
		}
#endif
		length = format->duration > 0 ? double(format->duration) / AV_TIME_BASE : 0.0;
#if defined(ANDROID_ENABLED) || defined(FFMPEG_TESTS_ENABLED)
		if (length > 0.0 && can_seek_on_worker() && String(format->iformat->name).get_slice(",", 0) == "mov") {
			// MP4's index is discovered before the producer owns the demuxer.
			// This immutable bounded snapshot is only a route hint; real decoded
			// poster/audio preparation still establishes seek completion.
			keyframe_seek_hint.capture(format->streams[video_stream]);
		}
#endif
		stream_metadata = FFmpegMediaMetadata::container(format, video_stream, p_path, length, live_hls);
		if (!packet || !frame || !queued_frame || !presentation_frame || !software_frame || !rgba_frame) {
			return _open_failed(r_error, "The video playback frames became unavailable during opening.");
		}
		return true;
	}

	bool start_read_ahead(String *r_error, bool p_after_finite_seek = false) {
#ifdef MODULE_MEDIA_STREAM_ENABLED
		if (!network_cancel) {
			return true;
		}
		const bool audio_read_ahead = audio_playback.is_valid() && bool(audio_playback->get_parameter(SNAME("_ffmpeg_can_read_ahead")));
		const double minimum_prefill = p_after_finite_seek ? 0.5 : 6.0;
		const Error started = packet_reader.is_started() ? OK : packet_reader.start(format, video_stream, network_cancel);
		if (started != OK) {
			return _open_failed(r_error, vformat("Could not start remote video packet read-ahead (error %d).", int(started)));
		}
		// Both producers run while the decoder worker waits for initial data.
		// No decoder, renderer or mixer call owns a network refill afterwards.
		if (audio_read_ahead) {
			audio_playback->set_parameter(SNAME("_ffmpeg_start_read_ahead"), minimum_prefill);
		}
		// Finite seek preroll can consume all compressed packets while preparing
		// the final image and audio tail. There is then nothing left to prefill.
		const bool seek_image_prepared = !live_hls && length > 0.0 && seek_target > 0.0 && !seek_preroll && decoded_image.is_valid();
		const uint64_t deadline = OS::get_singleton()->get_ticks_usec() + 30000000;
		while (!network_cancel->is_set()) {
			const int video_status = packet_reader.get_prefill_status(minimum_prefill);
			const int audio_status = audio_read_ahead ? int(audio_playback->get_parameter(SNAME("_ffmpeg_read_ahead_status"))) : 0;
			const bool video_ready = video_status == 0 || (seek_image_prepared && video_status == AVERROR_EOF);
			const bool audio_ready = audio_status == 0 || (seek_image_prepared && audio_status == AVERROR_EOF);
			const bool audio_failed = audio_read_ahead && int(audio_playback->get_parameter(SNAME("stream_error"))) != OK;
			if (video_ready && audio_ready && !audio_failed) {
				print_verbose(vformat("FFmpeg: video/audio packet prefill completed in %d ms.", (OS::get_singleton()->get_ticks_usec() + 30000000 - deadline) / 1000));
				return true;
			}
			if (!video_ready && video_status != AVERROR(EAGAIN)) {
				return _open_failed(r_error, vformat("Remote video packet read-ahead ended before buffering (FFmpeg error %d).", video_status));
			}
			if (audio_failed || (!audio_ready && audio_status != AVERROR(EAGAIN))) {
				return _open_failed(r_error, "Remote audio packet read-ahead failed before buffering. " + String(audio_playback->get_parameter(SNAME("_ffmpeg_error_message"))));
			}
			if (OS::get_singleton()->get_ticks_usec() >= deadline) {
				return _open_failed(r_error, "Timed out buffering remote video/audio packets.");
			}
			OS::get_singleton()->delay_usec(2000);
		}
		return _open_failed(r_error, "Live video/audio packet buffering was cancelled.");
#else
		return true;
#endif
	}

	void update(double p_delta) override {
		if (!playing || paused || !format || !codec) {
			return;
		}
		const bool preparing_poster = seek_preroll || preparing_live_start;
#if defined(ANDROID_ENABLED) && defined(__arm__)
		video_timing.observe(get_instance_id(), position, decoded_position);
#endif
		FFMPEG_TIMING_SCOPE(UPDATE);
#ifdef DEV_ENABLED
		DebugMeasure update_measure(debug_update_time);
		if (test_delay_above_height > 0 && codec->height > test_delay_above_height && test_video_delay_usec > 0) {
			OS::get_singleton()->delay_usec(test_video_delay_usec);
		}
#endif
		playback_clock += MAX(p_delta, 0.0);
		{
#ifdef DEV_ENABLED
			DebugMeasure audio_measure(debug_audio_time);
#endif
			_mix_audio(p_delta);
		}
		if (!playing) {
			return;
		}
		if (async_frames && frame_queue_full && !seek_preroll && !preparing_live_start) {
			return;
		}
#ifdef FFMPEG_FRAME_CONVERTER_AVAILABLE
		const bool parallel_conversion = use_conversion_worker && network_cancel && async_frames && !live_hls && length > 0.0 && !preparing_poster;
		if (parallel_conversion) {
			FFmpegFrameConverter::Result converted;
			if (frame_converter.take(converted)) {
				if (converted.error != OK || converted.image.is_null()) {
					stream_error = converted.error == OK ? ERR_INVALID_DATA : converted.error;
					playing = false;
					return;
				}
				if (!_publish_image(converted.image, converted.position)) {
					return;
				}
#if defined(ANDROID_ENABLED) && defined(__arm__)
				video_timing.converted(converted.image->get_width(), converted.image->get_height(), 2);
				video_timing.converted_on_worker(converted.scale_usec, converted.total_usec);
				video_timing.observe(get_instance_id(), position, decoded_position);
#endif
				return;
			}
			if (conversion_eof) {
				if (frame_converter.outstanding() == 0) {
					playing = false;
				}
				return;
			}
			if (frame_converter.outstanding() >= 2) {
				return;
			}
		}
#endif
		const double lead = async_frames && !seek_preroll && !preparing_live_start ? decode_ahead_seconds : 0.0;
		double target_clock = _get_target_clock() + lead;
		av_frame_unref(presentation_frame);
		const uint64_t decode_start = OS::get_singleton()->get_ticks_usec();
		bool frame_ready = false;
		double frame_position = position;
#ifdef FFMPEG_FRAME_CONVERTER_AVAILABLE
		if (deferred_conversion_frame && deferred_conversion_frame->format >= 0) {
			if (frame_converter.outstanding() > 0) {
				return;
			}
			av_frame_unref(frame);
			av_frame_move_ref(frame, deferred_conversion_frame);
			frame_position = deferred_conversion_position;
			frame_ready = true;
			if (network_cancel) {
				av_frame_ref(presentation_frame, frame);
			}
		} else
#endif
		if (queued_frame->format >= 0) {
			const double queued_position = queued_frame->best_effort_timestamp == AV_NOPTS_VALUE ? position : queued_frame->best_effort_timestamp * av_q2d(video_time_base) - timestamp_origin;
			if (queued_position > target_clock) {
				return;
			}
			av_frame_unref(frame);
			av_frame_move_ref(frame, queued_frame);
			frame_position = queued_position;
			frame_ready = true;
			if (network_cancel) {
				av_frame_ref(presentation_frame, frame);
			}
		}
		while (!frame_ready || (!async_frames && frame_position < target_clock - (network_cancel ? 0.0 : 0.1))) {
			// Decode reference frames, but avoid uploading stale frames. Limit catch-up work.
			if (OS::get_singleton()->get_ticks_usec() - decode_start >= 8000) {
				break;
			}
			if (frame_ready) {
				av_frame_unref(frame);
				frame_ready = false;
			}
			int receive_error;
			{
				FFMPEG_TIMING_SCOPE(RECEIVE);
				FFMPEG_SEEK_SCOPE(RECEIVE);
#ifdef DEV_ENABLED
				DebugMeasure receive_measure(debug_receive_time);
#endif
				receive_error = avcodec_receive_frame(codec, frame);
			}
			if (receive_error == AVERROR_EOF) {
#ifdef FFMPEG_FRAME_CONVERTER_AVAILABLE
				if (parallel_conversion && frame_converter.outstanding() > 0) {
					conversion_eof = true;
				} else
#endif
				{
					playing = false;
				}
				if (!network_cancel) {
					return;
				}
				break;
			}
			if (receive_error == AVERROR(EAGAIN)) {
				if (!packet_pending && !demux_eof) {
					if (network_cancel && presentation_frame->format >= 0) {
						// Publish the newest usable frame before a packet read
						// can wait for the next network segment. Keep that read
						// for the next worker update instead of hiding a frame
						// that already belongs on the consumed-audio timeline.
						break;
					}
					int read_error;
					{
						FFMPEG_SEEK_SCOPE(DEMUX);
						read_error =
#ifdef MODULE_MEDIA_STREAM_ENABLED
							packet_reader.is_started() ? packet_reader.read(packet) :
#endif
													   av_read_frame(format, packet);
					}
					packet_waiting = read_error == AVERROR(EAGAIN);
					if (read_error == AVERROR(EAGAIN)) {
						if (!network_cancel) {
							return;
						}
						break;
					}
					if (read_error < 0) {
						if (network_cancel && read_error != AVERROR_EOF) {
							stream_error = read_error == AVERROR(ENOSYS) ? ERR_UNAVAILABLE : ERR_CONNECTION_ERROR;
							if (read_error == AVERROR(ENOSYS)) {
								stream_error_message = "This HLS transition has no supported shared timeline or changes the track layout.";
							}
							playing = false;
							return;
						}
						demux_eof = true;
					} else if (packet->stream_index != video_stream) {
						av_packet_unref(packet);
						continue;
					} else {
						if (network_cancel && packet->dts != AV_NOPTS_VALUE && last_packet_dts != AV_NOPTS_VALUE) {
							// libavformat exposes discontinuous source DTS. We
							// cannot infer a shared epoch for separate inputs.
							// Reject a reset instead of dropping frames forever
							// or silently stitching unrelated audio/video clocks.
							const double previous = double(last_packet_dts) * av_q2d(video_time_base);
							const double current = double(packet->dts) * av_q2d(video_time_base);
							if (current < previous - 1.0) {
								stream_error = ERR_UNAVAILABLE;
								stream_error_message = vformat("The source timestamps changed by %.3f seconds; this media discontinuity is not supported.", current - previous);
								playing = false;
								av_packet_unref(packet);
								return;
							}
						}
						if (packet->dts != AV_NOPTS_VALUE) {
							last_packet_dts = packet->dts;
						}
						size_t extra_size = 0;
						const uint8_t *extra = av_packet_get_side_data(packet, AV_PKT_DATA_NEW_EXTRADATA, &extra_size);
						size_t changed_size = 0;
						if ((extra && extra_size) || av_packet_get_side_data(packet, AV_PKT_DATA_PARAM_CHANGE, &changed_size)) {
							keyframe_seek_hint.clear();
						}
						if (extra && extra_size) {
							// Keep fallback initialization consistent with the
							// new HLS MAP if hardware fails in a later epoch.
							if (extra_size > 1024 * 1024) {
								stream_error = ERR_INVALID_DATA;
								playing = false;
								return;
							}
							uint8_t *copy = static_cast<uint8_t *>(av_mallocz(extra_size + AV_INPUT_BUFFER_PADDING_SIZE));
							if (!copy) {
								stream_error = ERR_OUT_OF_MEMORY;
								playing = false;
								return;
							}
							memcpy(copy, extra, extra_size);
							av_freep(&video_parameters->extradata);
							video_parameters->extradata = copy;
							video_parameters->extradata_size = int(extra_size);
						}
						packet_pending = true;
					}
				}
				if (packet_pending && waiting_for_keyframe) {
					if (!(packet->flags & AV_PKT_FLAG_KEY)) {
						av_packet_unref(packet);
						packet_pending = false;
						continue;
					}
					waiting_for_keyframe = false;
				}
				if (decoder_draining) {
					if (!network_cancel) {
						return;
					}
					break;
				}
				int send_error;
				{
					FFMPEG_TIMING_SCOPE(SEND);
					FFMPEG_SEEK_SCOPE(SEND);
#ifdef DEV_ENABLED
					DebugMeasure send_measure(debug_send_time);
#endif
					send_error = avcodec_send_packet(codec, packet_pending ? packet : nullptr);
				}
				if (send_error == AVERROR(EAGAIN)) {
					continue;
				}
				if (send_error < 0) {
					if (_fallback_to_software("hardware packet decoding failed")) {
						return;
					}
					ERR_PRINT("FFmpeg: video packet decoding failed.");
					stream_error = ERR_INVALID_DATA;
					playing = false;
					return;
				}
				decoder_draining = !packet_pending;
				av_packet_unref(packet);
				packet_pending = false;
				continue;
			}
			if (receive_error < 0) {
				if (_fallback_to_software("hardware frame decoding failed")) {
					return;
				}
				ERR_PRINT("FFmpeg: video frame decoding failed.");
				stream_error = ERR_INVALID_DATA;
				playing = false;
				return;
			}
			frame_position = frame->best_effort_timestamp == AV_NOPTS_VALUE ? position : frame->best_effort_timestamp * av_q2d(video_time_base) - timestamp_origin;
			decoded_position = frame_position;
#ifdef DEV_ENABLED
			debug_decoded_frames++;
#endif
			target_clock = _get_target_clock() + lead;
			if (network_cancel && frame_position < 0.0) {
#ifdef DEV_ENABLED
				debug_negative_frames++;
#endif
				// A live video input can precede its paired audio's source
				// origin. Decode its reference frames without publishing a
				// negative playback position or displaying stale content.
				av_frame_unref(frame);
				continue;
			}
			if (seek_preroll && frame_position < seek_target) {
				if (!preparing_live_start && !live_hls && length > 0.0 && seek_target <= length && seek_target - frame_position <= 0.1) {
					// The container can end just after its last video timestamp.
					// Keep one candidate within the existing seek tolerance.
					av_frame_unref(late_frame);
					av_frame_move_ref(late_frame, frame);
					late_frame_position = frame_position;
				} else {
					av_frame_unref(frame);
				}
				continue;
			}
			const bool first_seek_frame = seek_preroll;
			seek_preroll = false;
			// The asynchronous frontend needs the first live CPU image as its
			// prepared poster, even when its timestamp is just after the origin.
			// Only subsequent frames wait for the shared presentation clock.
			if ((!first_seek_frame || (preparing_live_start && !async_frames)) && frame_position > target_clock) {
				av_frame_ref(queued_frame, frame);
				if (!network_cancel) {
					return;
				}
				break;
			}
			frame_ready = true;
			if (network_cancel) {
#ifdef DEV_ENABLED
				debug_late_discards += presentation_frame->format >= 0;
#endif
				av_frame_unref(presentation_frame);
				av_frame_ref(presentation_frame, frame);
			}
		}
		if (network_cancel && presentation_frame->format >= 0) {
			// Keep the newest frame at/before the audio clock even when the
			// decoder has already returned a future frame or hit its budget.
			av_frame_unref(frame);
			av_frame_move_ref(frame, presentation_frame);
			frame_position = frame->best_effort_timestamp == AV_NOPTS_VALUE ? position : frame->best_effort_timestamp * av_q2d(video_time_base) - timestamp_origin;
			frame_ready = true;
		}
		if (!frame_ready && (!playing
#ifdef FFMPEG_FRAME_CONVERTER_AVAILABLE
								|| conversion_eof
#endif
								) && stream_error == OK && late_frame->format >= 0) {
			// EOF can follow fewer than a full catch-up burst. Preserve the
			// true final decoded image rather than leaving an older texture.
			av_frame_unref(frame);
			av_frame_move_ref(frame, late_frame);
			frame_position = late_frame_position;
			frame_ready = true;
			if (demux_eof) {
				seek_preroll = false;
			}
		}
		if (!frame_ready) {
			return;
		}
		if (network_cancel && !_valid_remote_video_size(frame->width, frame->height)) {
			stream_error = ERR_INVALID_DATA;
			playing = false;
			return;
		}
		if (network_cancel && async_frames && !live_hls && length > 0.0 && playing && !preparing_poster &&
				frame_position < _get_target_clock() - 0.2 && frame_position - position < 0.1 - 0.000001 && late_frame_skips < 8) {
			// The frontend can discard queued images, but that happens after
			// expensive conversion. Preserve decoder reference frames while
			// skipping conversion of images already behind consumed audio.
			// Bound both skipped-frame count and source-time image spacing:
			// a continuously late decoder must still publish real images.
			// A seek's prepared poster must still represent its exact target.
#ifdef DEV_ENABLED
			debug_late_discards++;
#endif
			av_frame_unref(late_frame);
			av_frame_move_ref(late_frame, frame);
			late_frame_position = frame_position;
			late_frame_skips++;
			return;
		}
#ifdef DEV_ENABLED
		// Exercise late hardware failure without disabling the user's GPU.
		if (hardware_decoding && test_hardware_failure && position >= 0.2) {
			test_hardware_failure = false;
			if (!_fallback_to_software("injected hardware decoder failure")) {
				playing = false;
			} else {
				print_line("FFmpeg: injected hardware decoder failure recovered with software decoding.");
			}
			return;
		}
#endif
		FFMPEG_SEEK_SCOPE(CONVERT);
		AVFrame *display_frame = frame;
		if (_is_hardware_format(static_cast<AVPixelFormat>(frame->format))) {
			av_frame_unref(software_frame);
			int transfer_error;
			{
				FFMPEG_TIMING_SCOPE(TRANSFER);
#ifdef DEV_ENABLED
				DebugMeasure transfer_measure(debug_transfer_time);
#endif
				transfer_error = av_hwframe_transfer_data(software_frame, frame, 0);
			}
			if (transfer_error < 0) {
				if (_fallback_to_software("hardware frame transfer failed")) {
					return;
				}
				playing = false;
				stream_error = ERR_INVALID_DATA;
				return;
			}
			display_frame = software_frame;
		}
#ifdef FFMPEG_FRAME_CONVERTER_AVAILABLE
		if (parallel_conversion && playing) {
			bool eligible_format = display_frame->format == AV_PIX_FMT_NV12;
#ifdef FFMPEG_TESTS_ENABLED
			// Software-decoded local fixtures exercise the real queue/EOF path.
			eligible_format |= display_frame->format == AV_PIX_FMT_YUV420P;
#endif
			if (eligible_format && FFmpegFrameConverter::supports(display_frame)) {
				const Error queued = frame_converter.submit(display_frame, frame_position);
				if (queued == OK) {
					if (late_frame_position <= frame_position) {
						av_frame_unref(late_frame);
					}
					late_frame_skips = 0;
					return;
				}
				if (queued != ERR_BUSY && queued != ERR_CANT_CREATE) {
					stream_error = queued;
					playing = false;
					return;
				}
				if (queued == ERR_CANT_CREATE) {
					// Preserve the original synchronous converter if the OS cannot
					// create this optional performance worker.
					use_conversion_worker = false;
				}
			}
			if (frame_converter.outstanding() > 0) {
				// A changed size/format must follow every older completed image.
				// Keep the real frame separately from the decoder's future frame.
				if (!deferred_conversion_frame) {
					deferred_conversion_frame = av_frame_alloc();
				}
				if (!deferred_conversion_frame) {
					stream_error = ERR_OUT_OF_MEMORY;
					playing = false;
					return;
				}
				av_frame_move_ref(deferred_conversion_frame, frame);
				deferred_conversion_position = frame_position;
				return;
			}
		}
#endif
#ifdef DEV_ENABLED
		DebugMeasure convert_measure(debug_convert_time);
#endif
		const int width = display_frame->width;
		const int height = display_frame->height;
		const int64_t pixels = int64_t(width) * height;
		if (width <= 0 || height <= 0 || pixels > INT32_MAX / 4 || (network_cancel && pixels > 16777216)) {
			stream_error = ERR_INVALID_DATA;
			playing = false;
			return;
		}
		// swscale can write complete SIMD blocks past a tightly packed row.
		// Use FFmpeg's aligned, padded allocation rather than the Godot image
		// vector, and keep the full data/linesize arrays required by sws_scale.
		Vector<uint8_t> data;
		bool packed_output = false;
#if defined(ANDROID_ENABLED)
		// Only use tightly packed SIMD rows where no per-row padding is
		// required. Other sizes/formats retain FFmpeg's aligned allocation.
		packed_output = network_cancel && display_frame->format == AV_PIX_FMT_NV12 &&
				pixels >= 262144 && FFmpegPackedFrame::supports(width, height);
#endif
		if (packed_output) {
			FFMPEG_TIMING_SCOPE(PACK_PREPARE);
			if (FFmpegPackedFrame::prepare(rgba_frame, width, height, data) != OK) {
				stream_error = ERR_OUT_OF_MEMORY;
				playing = false;
				return;
			}
		} else if (rgba_frame->width != width || rgba_frame->height != height) {
			av_frame_unref(rgba_frame);
			rgba_frame->format = AV_PIX_FMT_RGBA;
			rgba_frame->width = width;
			rgba_frame->height = height;
			if (av_frame_get_buffer(rgba_frame, 32) < 0) {
				stream_error = ERR_OUT_OF_MEMORY;
				playing = false;
				return;
			}
		}
		if (av_frame_make_writable(rgba_frame) < 0) {
			stream_error = ERR_OUT_OF_MEMORY;
			playing = false;
			return;
		}
		bool frame_scaled = false;
#if defined(ANDROID_ENABLED) && defined(__arm__)
		if (network_cancel && display_frame->format == AV_PIX_FMT_NV12 && pixels >= 262144) {
			int converted;
			{
				FFMPEG_TIMING_SCOPE(SCALE);
				converted = threaded_scale.convert(display_frame, rgba_frame);
			}
			if (converted < 0) {
				stream_error = converted == AVERROR(ENOMEM) ? ERR_OUT_OF_MEMORY : ERR_INVALID_DATA;
				playing = false;
				return;
			}
			frame_scaled = true;
		}
#endif
		if (!frame_scaled) {
			scale = sws_getCachedContext(scale, width, height, static_cast<AVPixelFormat>(display_frame->format), width, height, AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
			if (!scale) {
				stream_error = ERR_OUT_OF_MEMORY;
				playing = false;
				return;
			}
		}
		if (!packed_output && data.resize(int(pixels * 4)) != OK) {
			stream_error = ERR_OUT_OF_MEMORY;
			playing = false;
			return;
		}
		if (!frame_scaled && sws_scale(scale, display_frame->data, display_frame->linesize, 0, height, rgba_frame->data, rgba_frame->linesize) != height) {
			stream_error = ERR_INVALID_DATA;
			playing = false;
			return;
		}
		if (packed_output) {
			FFMPEG_TIMING_SCOPE(PACK_FINISH);
			if (FFmpegPackedFrame::finish(rgba_frame, data) != OK) {
				stream_error = ERR_OUT_OF_MEMORY;
				playing = false;
				return;
			}
		} else {
			FFMPEG_TIMING_SCOPE(ROW_PACK);
			uint8_t *packed = data.ptrw();
			for (int y = 0; y < height; y++) {
				memcpy(packed + int64_t(y) * width * 4, rgba_frame->data[0] + int64_t(y) * rgba_frame->linesize[0], width * 4);
			}
		}
		if (packed_output && presented_frames == 0) {
#if defined(ANDROID_ENABLED) && defined(__arm__)
			const int conversion_threads = threaded_scale.get_threads();
#else
			const int conversion_threads = 1;
#endif
			print_verbose(vformat("FFmpeg: Android direct packed RGBA %dx%d conversion_threads=%d.", width, height, conversion_threads));
		}
		Ref<Image> image;
		{
			FFMPEG_TIMING_SCOPE(IMAGE_CREATE);
			image = Image::create_from_data(width, height, false, Image::FORMAT_RGBA8, data);
		}
#ifdef DEV_ENABLED
		convert_measure.stop();
		DebugMeasure texture_measure(debug_texture_time);
#endif
		if (!_publish_image(image, frame_position)) {
			return;
		}
#if defined(ANDROID_ENABLED) && defined(__arm__)
		video_timing.converted(width, height, frame_scaled ? threaded_scale.get_threads() : 1);
		video_timing.observe(get_instance_id(), position, decoded_position);
#endif
	}

	bool _publish_image(const Ref<Image> &p_image, double p_position) {
		if (p_image.is_null() || p_image->is_empty()) {
			stream_error = p_image.is_null() ? ERR_OUT_OF_MEMORY : ERR_INVALID_DATA;
			stream_error_message = "Could not prepare a valid video image.";
			playing = false;
			return false;
		}
		FFMPEG_TIMING_SCOPE(TEXTURE);
		if (async_frames) {
			decoded_image = p_image;
		} else if (texture.is_valid() && texture->get_width() == p_image->get_width() && texture->get_height() == p_image->get_height()) {
			texture->update(p_image);
		} else {
			texture = ImageTexture::create_from_image(p_image);
		}
		position = p_position;
		presented_frames++;
#ifdef FFMPEG_FRAME_CONVERTER_AVAILABLE
		if (!use_conversion_worker || late_frame_position <= p_position)
#endif
		{
			av_frame_unref(late_frame);
		}
		late_frame_skips = 0;
#ifdef FFMPEG_TESTS_ENABLED
		if (parallel_audio_preparation && test_video_seek_prepared) {
			test_video_seek_prepared(test_video_seek_userdata);
		}
#endif
#ifdef DEV_ENABLED
		if (debug_first_presented_position < 0.0) {
			debug_first_presented_position = p_position;
		}
#endif
		return true;
	}

	bool can_seek_on_worker() const {
#ifdef MODULE_MEDIA_STREAM_ENABLED
		return network_cancel && format && format->pb && (format->pb->seekable & AVIO_SEEKABLE_NORMAL) && !live_hls && !String(format->iformat->name).contains("hls");
#else
		return false;
#endif
	}
	bool seek_on_worker(double p_position) {
		FFMPEG_SEEK_SESSION(p_position);
#ifdef MODULE_MEDIA_STREAM_ENABLED
#ifdef FFMPEG_FRAME_CONVERTER_AVAILABLE
		frame_converter.clear();
		if (deferred_conversion_frame) {
			av_frame_unref(deferred_conversion_frame);
		}
		conversion_eof = false;
#endif
#if defined(ANDROID_ENABLED) && defined(__arm__)
		video_timing.seek();
#endif
		if (!can_seek_on_worker()) {
			print_verbose("FFmpeg: video seek requires a fresh input.");
			return false;
		}
		const uint64_t began = OS::get_singleton()->get_ticks_usec();
		bool android_seek_optimizations = false;
#ifdef ANDROID_ENABLED
		android_seek_optimizations = true;
#elif defined(FFMPEG_TESTS_ENABLED)
		android_seek_optimizations = test_android_seek_optimizations;
#endif
		const double forward = p_position - position;
		const bool small_forward = forward >= 0.1 && forward <= 2.0 && decoded_position < p_position;
		const bool buffered_forward = packet_reader.is_started() && !demux_eof && !decoder_draining && !waiting_for_keyframe &&
				small_forward && packet_reader.has_prefill(forward + 0.5);
		bool prefer_warm_decoder = false;
#ifdef ANDROID_ENABLED
		// MediaCodec can already hold decoded reference work beyond the last
		// presented frame. Keep that context and the prefetched packets for a
		// bounded correction rather than force synchronous container reads.
		prefer_warm_decoder = hardware_decoding && codec && codec->codec &&
				String(codec->codec->name).ends_with("_mediacodec");
#endif
#ifdef FFMPEG_TESTS_ENABLED
		prefer_warm_decoder |= test_prefer_warm_seek;
#endif
		prefer_warm_decoder = prefer_warm_decoder && Math::is_finite(length) && length > 0.0 && codec &&
				codec->width > 0 && codec->width <= 1920 && codec->height > 0 && codec->height <= 1080;
		double indexed_position = 0.0;
		const bool indexed_hint = android_seek_optimizations && small_forward && keyframe_seek_hint.prefer_container_seek(p_position, timestamp_origin, decoded_position, indexed_position);
		const bool indexed_seek = indexed_hint && !(buffered_forward && prefer_warm_decoder);
		// A small forward correction can consume reference frames already in
		// the bounded packet queue. Seeking the container backwards to its GOP
		// keyframe needlessly decodes those earlier frames a second time. The
		// producer keeps sole demuxer ownership; this path never seeks/flushes it.
		if (buffered_forward && !indexed_seek) {
			if (indexed_hint) {
				print_verbose("FFmpeg: buffered forward video seek retained the warm decoder and prefetched packets.");
			}
			if (audio_playback.is_valid()) {
				audio_playback->set_parameter(android_seek_optimizations ? SNAME("_ffmpeg_prepare_buffered_forward_seek") : SNAME("_ffmpeg_prepare_reuse_seek"), true);
			}
			av_frame_unref(queued_frame);
			av_frame_unref(presentation_frame);
			stream_error = OK;
			stream_error_message = String();
			playing = true;
			_prepare_seek_output(p_position);
			forward_seek_count++;
			print_verbose(vformat("FFmpeg: buffered forward video seek prepared in %d ms (error %d).", (OS::get_singleton()->get_ticks_usec() - began) / 1000, int(stream_error)));
			return stream_error == OK;
		}
		// The decode worker joins both packet producers before reusing their
		// formats. Live playlists retain their fresh-manifest reopen path.
		{
			FFMPEG_SEEK_SCOPE(STOP_READER);
			packet_reader.stop(false);
		}
		packet_reader.reset();
		if (audio_playback.is_valid()) {
			audio_playback->set_parameter(android_seek_optimizations && small_forward ? SNAME("_ffmpeg_prepare_buffered_forward_seek") : SNAME("_ffmpeg_prepare_reuse_seek"), true);
		}
		format->pb->error = 0;
		format->pb->eof_reached = 0;
		stream_error = OK;
		stream_error_message = String();
		playing = true;
		seek(p_position);
		if (indexed_seek && stream_error == OK) {
			indexed_seek_count++;
			print_verbose(vformat("FFmpeg: indexed forward video seek used hint %.6f for target %.6f, prepared in %d ms.", indexed_position, p_position, (OS::get_singleton()->get_ticks_usec() - began) / 1000));
		}
		print_verbose(vformat("FFmpeg: retained video seek prepared in %d ms (error %d).", (OS::get_singleton()->get_ticks_usec() - began) / 1000, int(stream_error)));
		return stream_error == OK;
#else
		return false;
#endif
	}
	void play() override {
		if (live_start_prepared) {
			// Initial live preroll has already selected the first source frame
			// and trimmed audio. A new seek would reopen/change the live edge.
			live_start_prepared = false;
			playing = true;
			playback_clock = 0.0;
			if (audio_playback.is_valid()) {
				audio_playback->start_playback(0.0);
			}
			return;
		}
		// A newly opened live input need not support seeking to its beginning.
		if (!network_cancel || position > 0) {
			seek(0.0);
		}
		playing = true;
		playback_clock = position;
		if (audio_playback.is_valid()) {
			audio_playback->start_playback(position);
		}
	}
	void stop() override {
		playing = false;
		if (audio_playback.is_valid()) {
			audio_playback->stop_playback();
		}
		seek(0.0);
	}
	bool is_playing() const override { return playing; }
	void set_paused(bool p_paused) override {
		// update() is paused too; preserve the audio cursor and rejected samples.
		paused = p_paused;
	}
	bool is_paused() const override { return paused; }
	double get_length() const override { return length; }
	double get_playback_position() const override { return position; }
	void seek(double p_time) override {
		FFMPEG_SEEK_SESSION(p_time);
#ifdef FFMPEG_FRAME_CONVERTER_AVAILABLE
		frame_converter.clear();
		if (deferred_conversion_frame) {
			av_frame_unref(deferred_conversion_frame);
		}
		conversion_eof = false;
#endif
#ifdef MODULE_MEDIA_STREAM_ENABLED
		if (packet_reader.is_started()) {
			// Public asynchronous seeks reopen a fresh generation. Never seek
			// a demuxer while its packet producer owns it.
			stream_error = ERR_UNAVAILABLE;
			return;
		}
#endif
		if (format && codec && packet && queued_frame && video_stream >= 0) {
			int seek_error;
			{
				FFMPEG_SEEK_SCOPE(CONTAINER_SEEK);
				seek_error = av_seek_frame(format, video_stream, int64_t((p_time + timestamp_origin) / av_q2d(video_time_base)), AVSEEK_FLAG_BACKWARD);
			}
			if (seek_error < 0) {
				stream_error = ERR_UNAVAILABLE;
				return;
			}
			{
				FFMPEG_SEEK_SCOPE(FLUSH);
				avcodec_flush_buffers(codec);
			}
			last_packet_dts = AV_NOPTS_VALUE;
			av_frame_unref(queued_frame);
			av_frame_unref(presentation_frame);
			av_packet_unref(packet);
			packet_pending = false;
			demux_eof = false;
			decoder_draining = false;
			waiting_for_keyframe = false;
#ifdef MODULE_MEDIA_STREAM_ENABLED
			bool prefetch_preroll = false;
#if defined(ANDROID_ENABLED) && (defined(__arm__) || defined(__aarch64__))
			prefetch_preroll = hardware_decoding && codec->codec && String(codec->codec->name).ends_with("_mediacodec");
#endif
#ifdef FFMPEG_TESTS_ENABLED
			prefetch_preroll |= test_seek_read_ahead;
#endif
			if (prefetch_preroll && can_seek_on_worker() && Math::is_finite(length) && length > 0.0 &&
					codec->width > 0 && codec->width <= 1920 && codec->height > 0 && codec->height <= 1080) {
				// Seeking/flushing is complete. The same bounded producer can now
				// own the demuxer while preroll consumes packets and feeds the codec.
				// Do not wait for prefill here: that would serialize the work again.
#ifdef FFMPEG_TESTS_ENABLED
				const Error started = test_seek_read_ahead_start_failure ? ERR_CANT_CREATE : packet_reader.start(format, video_stream, network_cancel);
#else
				const Error started = packet_reader.start(format, video_stream, network_cancel);
#endif
				if (started != OK) {
					stream_error = started;
					stream_error_message = "Could not start video packet read-ahead during seek preparation.";
					return;
				}
				seek_read_ahead_active = true;
				seek_read_ahead_count++;
				print_verbose("FFmpeg: bounded video packet read-ahead started before seek preroll.");
#ifdef FFMPEG_TESTS_ENABLED
				if (test_seek_read_ahead_started) {
					test_seek_read_ahead_started(test_seek_read_ahead_userdata);
				}
#endif
			}
#endif
			_prepare_seek_output(p_time);
			seek_read_ahead_active = false;
		}
	}
	void _prepare_seek_output(double p_time) {
		const uint64_t preparation_begin = OS::get_singleton()->get_ticks_usec();
#ifdef MODULE_MEDIA_STREAM_ENABLED
		bool android_seek_preroll = false;
#ifdef ANDROID_ENABLED
		android_seek_preroll = true;
#elif defined(FFMPEG_TESTS_ENABLED)
		android_seek_preroll = test_android_seek_optimizations || test_seek_read_ahead || use_parallel_seek;
#endif
#endif
		Thread audio_thread;
		AudioSeekTask audio_task;
		bool audio_thread_started = false;
		struct JoinAudio {
			Thread &thread;
			bool &active;
			~JoinAudio() {
				if (thread.is_started()) {
					thread.wait_to_finish();
				}
				active = false;
			}
		} join_audio{ audio_thread, parallel_audio_preparation };
		av_frame_unref(late_frame);
		late_frame_skips = 0;
		pending_audio.clear();
		pending_audio_offset = 0;
		audio_frames_due = 0.0;
		audio_prefill_started = false;
		if (audio_playback.is_valid()) {
			// A shorter soundtrack may already have reached EOF. A seek in
			// an active video must reactivate it, without unpausing output.
			audio_task.playback = audio_playback;
			audio_task.position = p_time;
			audio_task.start = playing;
#if defined(THREADS_ENABLED) && defined(MODULE_MEDIA_STREAM_ENABLED)
			if (use_parallel_seek && can_seek_on_worker() && length > 0.0 && !network_cancel->is_set() &&
					bool(audio_playback->get_parameter(SNAME("_ffmpeg_reusable_seek")))) {
				// These are independent codec/demuxer instances. The parent must
				// not read or mix audio until the task has joined below.
				parallel_audio_preparation = true;
				audio_thread_started = audio_thread.start(AudioSeekTask::run, &audio_task) != Thread::UNASSIGNED_ID;
				parallel_seek_count += audio_thread_started;
				if (!audio_thread_started) {
					parallel_audio_preparation = false;
				}
			}
#endif
			if (!audio_thread_started) {
				AudioSeekTask::run(&audio_task);
#ifdef ANDROID_ENABLED
				if (seek_profile) {
					seek_profile->audio_usec = audio_task.elapsed_usec;
				}
#endif
			}
			if (!audio_thread_started && network_cancel && int(audio_playback->get_parameter(SNAME("stream_error"))) != OK) {
				stream_error = ERR_UNAVAILABLE;
				return;
			}
		}
		const uint64_t video_begin = OS::get_singleton()->get_ticks_usec();
		position = p_time;
		playback_clock = p_time;
		if (network_cancel) {
			// A demuxer seeks to a preceding keyframe. Decode/discard that
			// preroll on the worker before publishing readiness, including
			// when the caller is paused. Audio has not advanced yet.
			seek_target = p_time;
			seek_preroll = true;
			const bool was_playing = playing;
			const bool was_paused = paused;
			playing = true;
			paused = false;
			const uint64_t deadline = OS::get_singleton()->get_ticks_usec() + 30000000;
			while (seek_preroll && playing && stream_error == OK && !network_cancel->is_set() && OS::get_singleton()->get_ticks_usec() < deadline) {
				update(0.0);
#ifdef MODULE_MEDIA_STREAM_ENABLED
				if (android_seek_preroll && seek_preroll && packet_waiting && packet_reader.is_started()) {
					// A nonblocking empty queue must leave CPU time for its producer.
					OS::get_singleton()->delay_usec(1000);
				}
#endif
			}
			paused = was_paused;
			playing = was_playing;
			if (seek_preroll && stream_error == OK) {
				stream_error = ERR_UNAVAILABLE;
			}
		}
		const uint64_t video_elapsed = OS::get_singleton()->get_ticks_usec() - video_begin;
#ifdef ANDROID_ENABLED
		if (seek_profile) {
			seek_profile->video_usec = video_elapsed;
		}
#endif
		if (audio_thread_started) {
			// Join even after video failure/cancellation: the stack task and its
			// audio reference must outlive all work. Both existing preroll paths
			// retain their original finite deadlines and cancellation checks.
			audio_thread.wait_to_finish();
			parallel_audio_preparation = false;
#ifdef ANDROID_ENABLED
			if (seek_profile) {
				seek_profile->audio_usec = audio_task.elapsed_usec;
				seek_profile->parallel_audio = true;
			}
#endif
			if (stream_error == OK && int(audio_playback->get_parameter(SNAME("stream_error"))) != OK) {
				stream_error = ERR_UNAVAILABLE;
			}
		}
		if (network_cancel && network_cancel->is_set() && stream_error == OK) {
			stream_error = ERR_UNAVAILABLE;
			stream_error_message = "Video seek preparation was cancelled.";
		}
		if (audio_thread_started) {
			if (stream_error == OK) {
				// Restore the same bounded real-PCM prefill that serial video
				// preroll normally prepares; no buffering silence is introduced.
				_mix_audio(0.0);
			}
			print_verbose(vformat("FFmpeg: parallel seek preparation audio=%d ms video=%d ms total=%d ms error=%d.",
					audio_task.elapsed_usec / 1000, video_elapsed / 1000, (OS::get_singleton()->get_ticks_usec() - preparation_begin) / 1000, int(stream_error)));
		}
	}
	Ref<Texture2D> get_texture() const override { return texture; }
#ifdef FFMPEG_TESTS_ENABLED
	void set_test_seek_read_ahead_gate(void (*p_callback)(void *), void *p_userdata) {
		test_seek_read_ahead_started = p_callback;
		test_seek_read_ahead_userdata = p_userdata;
	}
	Ref<AudioStreamPlayback> get_test_audio_playback() const { return audio_playback; }
	bool prepare_test_image_publication() {
		late_frame = av_frame_alloc();
		return late_frame != nullptr;
	}
	void set_test_conversion_gate(void (*p_callback)(void *), void *p_userdata) { frame_converter.set_work_gate(p_callback, p_userdata); }
	void set_test_video_seek_prepared(void (*p_callback)(void *), void *p_userdata) {
		test_video_seek_prepared = p_callback;
		test_video_seek_userdata = p_userdata;
	}
#endif
	int get_channels() const override { return audio_playback.is_valid() ? 2 : 0; }
	int get_mix_rate() const override { return audio_playback.is_valid() ? int(AudioServer::get_singleton()->get_mix_rate()) : 0; }
	void set_audio_playback_position(double p_position) override {
		if (network_cancel) {
			audio_position = p_position;
			audio_clock_available = true;
		}
	}
	void set_audio_playback_position_callback(AudioPlaybackPositionCallback p_callback, void *p_userdata) override {
		audio_clock_callback = p_callback;
		audio_clock_userdata = p_userdata;
	}
};

Ref<VideoStreamPlayback> VideoStreamMedia::instantiate_playback() {
#ifdef MODULE_MEDIA_STREAM_ENABLED
	if (FFmpegFileIO::is_remote(get_file())) {
		return ffmpeg_async_video(get_file(), get_http_headers(), get_audio_file(), get_audio_http_headers(), is_live_dvr_enabled(), is_http_allowed());
	}
#endif
	Ref<VideoStreamPlaybackFFmpeg> playback;
	playback.instantiate();
	if (!playback->open_file(get_file())) {
		return Ref<VideoStreamPlayback>();
	}
	return playback;
}

Ref<VideoStreamPlayback> ffmpeg_open_video_on_worker(const String &p_path, const Dictionary &p_headers, const SafeFlag *p_cancel, const String &p_audio_file, const Dictionary &p_audio_headers, String *r_error, FFmpegDVRWindow *p_dvr, bool p_allow_http) {
	Ref<VideoStreamPlaybackFFmpeg> playback;
	playback.instantiate();
	playback->use_async_frames();
	return playback->open_file(p_path, p_headers, p_cancel, p_audio_file, p_audio_headers, r_error, p_dvr, p_allow_http) ? Ref<VideoStreamPlayback>(playback) : Ref<VideoStreamPlayback>();
}

bool ffmpeg_start_video_read_ahead(const Ref<VideoStreamPlayback> &p_playback, String *r_error, bool p_after_finite_seek) {
	Ref<VideoStreamPlaybackFFmpeg> playback = p_playback;
	if (playback.is_null()) {
		if (r_error) {
			*r_error = "The native video playback is unavailable.";
		}
		return false;
	}
	return playback->start_read_ahead(r_error, p_after_finite_seek);
}

bool ffmpeg_seek_video_on_worker(const Ref<VideoStreamPlayback> &p_playback, double p_position) {
	Ref<VideoStreamPlaybackFFmpeg> playback = p_playback;
	return playback.is_valid() && playback->seek_on_worker(p_position);
}

#ifdef FFMPEG_TESTS_ENABLED
void ffmpeg_test_video_seek_read_ahead_gate(const Ref<VideoStreamPlayback> &p_playback, void (*p_callback)(void *), void *p_userdata) {
	Ref<VideoStreamPlaybackFFmpeg> playback = p_playback;
	if (playback.is_valid()) {
		playback->set_test_seek_read_ahead_gate(p_callback, p_userdata);
	}
}

void ffmpeg_test_parallel_seek_gates(const Ref<VideoStreamPlayback> &p_playback, void (*p_audio)(void *), void (*p_video)(void *), void *p_userdata) {
	Ref<VideoStreamPlaybackFFmpeg> playback = p_playback;
	if (playback.is_valid()) {
		playback->set_test_video_seek_prepared(p_video, p_userdata);
		ffmpeg_test_audio_seek_gate(playback->get_test_audio_playback(), p_audio, p_userdata);
	}
}

Dictionary ffmpeg_test_invalid_image_publication(bool p_async, bool p_empty) {
	Ref<VideoStreamPlaybackFFmpeg> playback;
	playback.instantiate();
	const bool prepared = playback->prepare_test_image_publication();
	if (p_async) {
		playback->use_async_frames();
	}
	Vector<uint8_t> bytes;
	bytes.resize(16);
	bytes.fill(255);
	Ref<Image> image = Image::create_from_data(2, 2, false, Image::FORMAT_RGBA8, bytes);
	const bool first = prepared && playback->_publish_image(image, 2.0);
	playback->play();
	Ref<Texture2D> previous_texture = playback->get_texture();
	Ref<Image> invalid;
	if (p_empty) {
		invalid.instantiate();
	}
	const bool second = playback->_publish_image(invalid, 8.0);
	Ref<Image> retained = playback->get(SNAME("_ffmpeg_cpu_frame"));
	Dictionary result;
	result["first"] = first;
	result["second"] = second;
	result["position"] = playback->get_playback_position();
	result["frames"] = playback->get(SNAME("_ffmpeg_presented_frames"));
	result["error"] = playback->get(SNAME("stream_error"));
	result["message"] = playback->get(SNAME("_ffmpeg_error_message"));
	result["playing"] = playback->is_playing();
	result["retained"] = p_async ? retained == image : playback->get_texture() == previous_texture;
	return result;
}

void ffmpeg_test_set_conversion_gate(const Ref<VideoStreamPlayback> &p_playback, void (*p_callback)(void *), void *p_userdata) {
	Ref<VideoStreamPlaybackFFmpeg> playback = p_playback;
	if (playback.is_valid()) {
		playback->set_test_conversion_gate(p_callback, p_userdata);
	}
}

Ref<AudioStreamPlayback> ffmpeg_test_paired_audio(const Ref<VideoStreamPlayback> &p_playback) {
	Ref<VideoStreamPlaybackFFmpeg> playback = p_playback;
	return playback.is_valid() ? playback->get_test_audio_playback() : Ref<AudioStreamPlayback>();
}
#endif

bool ffmpeg_can_reuse_video_seek(const Ref<VideoStreamPlayback> &p_playback) {
	Ref<VideoStreamPlaybackFFmpeg> playback = p_playback;
	return playback.is_valid() && playback->can_seek_on_worker();
}

void VideoStreamMedia::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_allow_http", "enabled"), &VideoStreamMedia::set_allow_http);
	ClassDB::bind_method(D_METHOD("is_http_allowed"), &VideoStreamMedia::is_http_allowed);
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "allow_http"), "set_allow_http", "is_http_allowed");
	ClassDB::bind_method(D_METHOD("set_live_dvr_enabled", "enabled"), &VideoStreamMedia::set_live_dvr_enabled);
	ClassDB::bind_method(D_METHOD("is_live_dvr_enabled"), &VideoStreamMedia::is_live_dvr_enabled);
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "live_dvr_enabled"), "set_live_dvr_enabled", "is_live_dvr_enabled");
#ifdef MODULE_MEDIA_STREAM_ENABLED
	ClassDB::bind_method(D_METHOD("set_http_headers", "headers"), &VideoStreamMedia::set_http_headers);
	ClassDB::bind_method(D_METHOD("get_http_headers"), &VideoStreamMedia::get_http_headers);
	ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "http_headers"), "set_http_headers", "get_http_headers");
	ClassDB::bind_method(D_METHOD("set_audio_file", "file"), &VideoStreamMedia::set_audio_file);
	ClassDB::bind_method(D_METHOD("get_audio_file"), &VideoStreamMedia::get_audio_file);
	ADD_PROPERTY(PropertyInfo(Variant::STRING, "audio_file"), "set_audio_file", "get_audio_file");
	ClassDB::bind_method(D_METHOD("set_audio_http_headers", "headers"), &VideoStreamMedia::set_audio_http_headers);
	ClassDB::bind_method(D_METHOD("get_audio_http_headers"), &VideoStreamMedia::get_audio_http_headers);
	ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "audio_http_headers"), "set_audio_http_headers", "get_audio_http_headers");
#endif
}

Ref<Resource> ResourceFormatLoaderMedia::load(const String &p_path, const String &, Error *r_error, bool, float *, CacheMode) {
	String extension = p_path.get_extension().to_lower();
	Ref<Resource> stream;
	if (extension == "mp4" || extension == "m4v" || extension == "mov" || extension == "mkv" || extension == "webm" || extension == "ogv") {
		Ref<VideoStreamMedia> video_stream;
		video_stream.instantiate();
		video_stream->set_file(p_path);
		stream = video_stream;
	} else {
		Ref<AudioStreamMedia> audio_stream;
		audio_stream.instantiate();
		audio_stream->set_file(p_path);
		stream = audio_stream;
	}
	if (r_error) {
		*r_error = OK;
	}
	return stream;
}

void ResourceFormatLoaderMedia::get_recognized_extensions(List<String> *p_extensions) const {
	p_extensions->push_back("mp4");
	p_extensions->push_back("m4v");
	p_extensions->push_back("mov");
	p_extensions->push_back("mkv");
	p_extensions->push_back("webm");
	p_extensions->push_back("ogv");
	p_extensions->push_back("mp3");
	p_extensions->push_back("m4a");
	p_extensions->push_back("aac");
	p_extensions->push_back("flac");
	p_extensions->push_back("ogg");
	p_extensions->push_back("opus");
	p_extensions->push_back("wav");
}

static bool _media_has_imported_resource(const String &p_path) {
	ResourceFormatImporter *importer = ResourceFormatImporter::get_singleton();
	// Keep/Skip sidecars have no imported resource type; raw loading still applies.
	return importer && FileAccess::exists(p_path + ".import") && !importer->get_resource_type(p_path).is_empty();
}

bool ResourceFormatLoaderMedia::recognize_path(const String &p_path, const String &p_for_type) const {
	// Imported resources may contain the only copy shipped in an exported PCK.
	// Let ResourceFormatImporter load them instead of opening the missing source.
	return ResourceFormatLoader::recognize_path(p_path, p_for_type) && !_media_has_imported_resource(p_path);
}

bool ResourceFormatLoaderMedia::handles_type(const String &p_type) const {
	return p_type == "VideoStreamMedia" || p_type == "AudioStreamMedia";
}
String ResourceFormatLoaderMedia::get_resource_type(const String &p_path) const {
	String extension = p_path.get_extension().to_lower();
	if (extension == "mp4" || extension == "m4v" || extension == "mov" || extension == "mkv" || extension == "webm" || extension == "ogv") {
		return _media_has_imported_resource(p_path) ? String() : String("VideoStreamMedia");
	}
	if (extension == "mp3" || extension == "m4a" || extension == "aac" || extension == "flac" || extension == "ogg" || extension == "opus" || extension == "wav") {
		return _media_has_imported_resource(p_path) ? String() : String("AudioStreamMedia");
	}
	return String();
}
