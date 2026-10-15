#include "storm/storm_svid.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

#ifdef USE_SDL3
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_pixels.h>
#include <SDL3/SDL_rect.h>
#include <SDL3/SDL_render.h>
#include <SDL3/SDL_surface.h>
#include <SDL3/SDL_timer.h>

#ifndef NOSOUND
#include <SDL3/SDL_audio.h>
#endif
#else
#include <SDL.h>

#ifndef NOSOUND
#include "utils/aulib.hpp"
#include "utils/push_aulib_decoder.h"
#endif
#endif

#include <SmackerDecoder.h>

#include "engine/assets.hpp"
#include "engine/dx.h"
#include "engine/palette.h"
#include "options.h"
#include "utils/display.h"
#include "utils/log.hpp"
#include "utils/sdl_compat.h"
#include "utils/sdl_wrap.h"

#ifdef __DREAMCAST__
#include "platform/dreamcast/dc_stream_buffer.hpp"
#endif
#ifdef __DREAMCAST__
#include <cstring>

#include <arch/timer.h>

#include "platform/dreamcast/dc_perf.hpp"
#include "platform/dreamcast/dc_video.h"

extern "C" unsigned long long SDL_DC_AudioCpuTime(void);
#endif

namespace devilution {
namespace {

#ifdef __DREAMCAST__
unsigned long long SVidSoundCpuAtStart = 0;
#endif

#ifndef NOSOUND
#ifdef USE_SDL3
SDL_AudioStream *SVidAudioStream;
bool SVidAutoStreamEnabled;
#else
std::optional<Aulib::Stream> SVidAudioStream;
PushAulibDecoder *SVidAudioDecoder;
#endif
std::uint8_t SVidAudioDepth;
std::unique_ptr<int16_t[]> SVidAudioBuffer;
#endif

// Smacker's atomic time unit is a one hundred thousand's of a second (i.e. 0.01 millisecond, or 10 microseconds).
// We use SDL ticks for timing, which have millisecond resolution.
// There are 100 Smacker time units in a millisecond.
constexpr uint64_t SmackerTimeUnit = 100;
constexpr uint64_t TimeMsToSmk(uint64_t ms) { return ms * SmackerTimeUnit; }
constexpr uint64_t TimeSmkToMs(uint64_t time) { return time / SmackerTimeUnit; };
uint64_t GetTicksSmk()
{
#if SDL_VERSION_ATLEAST(2, 0, 18) && !defined(USE_SDL3)
	return TimeMsToSmk(SDL_GetTicks64());
#else
	return TimeMsToSmk(SDL_GetTicks());
#endif
}

uint32_t SVidWidth, SVidHeight;
bool SVidLoop;
SmackerHandle SVidHandle;
std::unique_ptr<uint8_t[]> SVidFrameBuffer;
SDLPaletteUniquePtr SVidPalette;
SDLSurfaceUniquePtr SVidSurface;

// The end of the current frame (time in SMK time units from the start of the program).
uint64_t SVidFrameEnd;
// The length of a frame in SMK time units.
uint32_t SVidFrameLength;

bool IsLandscapeFit(unsigned long srcW, unsigned long srcH, unsigned long dstW, unsigned long dstH)
{
	return srcW * dstH > dstW * srcH;
}

#ifdef USE_SDL1
// Whether we've changed the video mode temporarily for SVid.
// If true, we must restore it once the video has finished playing.
bool IsSVidVideoMode = false;

// Set the video mode close to the SVid resolution while preserving aspect ratio.
void TrySetVideoModeToSVidForSDL1()
{
	const SDL_Surface *display = SDL_GetVideoSurface();
#if defined(SDL1_VIDEO_MODE_SVID_FLAGS)
	const int flags = SDL1_VIDEO_MODE_SVID_FLAGS;
#elif defined(SDL1_VIDEO_MODE_FLAGS)
	const int flags = SDL1_VIDEO_MODE_FLAGS;
#else
	const int flags = display->flags;
#endif
#ifdef SDL1_FORCE_SVID_VIDEO_MODE
	IsSVidVideoMode = true;
#else
	IsSVidVideoMode = (flags & (SDL_FULLSCREEN | SDL_NOFRAME)) != 0;
#endif
	if (!IsSVidVideoMode)
		return;

	int w;
	int h;
	if (IsLandscapeFit(SVidWidth, SVidHeight, display->w, display->h)) {
		w = SVidWidth;
		h = SVidWidth * display->h / display->w;
	} else {
		w = SVidHeight * display->w / display->h;
		h = SVidHeight;
	}

#ifndef SDL1_FORCE_SVID_VIDEO_MODE
	if (!SDL_VideoModeOK(w, h, /*bpp=*/display->format->BitsPerPixel, flags)) {
		IsSVidVideoMode = false;

		// Get available fullscreen/hardware modes
		SDL_Rect **modes = SDL_ListModes(nullptr, flags);

		// Check is there are any modes available.
		if (modes == reinterpret_cast<SDL_Rect **>(0)
		    || modes == reinterpret_cast<SDL_Rect **>(-1)) {
			return;
		}

		// Search for a usable video mode
		bool found = false;
		for (int i = 0; modes[i]; i++) {
			if (modes[i]->w == w || modes[i]->h == h) {
				found = true;
				break;
			}
		}
		if (!found)
			return;
		IsSVidVideoMode = true;
	}
#endif
	SetVideoMode(w, h, display->format->BitsPerPixel, flags);
}
#endif

#ifndef NOSOUND
// Returns the volume scaled to [0.0F, 1.0F] range.
float GetVolume() { return static_cast<float>(*GetOptions().Audio.soundVolume - VOLUME_MIN) / -VOLUME_MIN; }

bool ShouldPushAudioData()
{
#ifdef USE_SDL3
	return SVidAudioStream != nullptr && SVidAutoStreamEnabled;
#else
	return SVidAudioStream && SVidAudioStream->isPlaying();
#endif
}
#endif

bool SVidLoadNextFrame()
{
	if (Smacker_GetCurrentFrameNum(SVidHandle) >= Smacker_GetNumFrames(SVidHandle)) {
		if (!SVidLoop) {
			return false;
		}

		Smacker_Rewind(SVidHandle);
	}

	SVidFrameEnd += SVidFrameLength;

	Smacker_GetNextFrame(SVidHandle);
	Smacker_GetFrame(SVidHandle, SVidFrameBuffer.get());

	return true;
}

void UpdatePalette()
{
	constexpr size_t NumColors = 256;
	uint8_t paletteData[NumColors * 3];
	Smacker_GetPalette(SVidHandle, paletteData);

	SDL_Color *colors = SVidPalette->colors;
	for (unsigned i = 0; i < NumColors; ++i) {
		colors[i].r = paletteData[i * 3];
		colors[i].g = paletteData[i * 3 + 1];
		colors[i].b = paletteData[i * 3 + 2];
#ifndef USE_SDL1
		colors[i].a = SDL_ALPHA_OPAQUE;
#endif
	}

#ifdef __DREAMCAST__
	// The present step converts through its own colour table (dc_video.cpp).
	dc::UpdatePaletteRange(colors, 0, NumColors);
#endif
#ifdef USE_SDL1
#if SDL1_VIDEO_MODE_BPP == 8
	// When the video surface is 8bit, we need to set the output palette.
	SDL_SetColors(SDL_GetVideoSurface(), colors, 0, NumColors);
#endif
	if (SDL_SetPalette(SVidSurface.get(), SDL_LOGPAL, colors, 0, NumColors) <= 0) {
		ErrSdl();
	}
#else
	if (!SDLC_SetSurfacePalette(SVidSurface.get(), SVidPalette.get())) {
		ErrSdl();
	}

	const SDL_Surface *surface = GetOutputSurface();
	if (SDLC_SURFACE_BITSPERPIXEL(surface) == 8) {
		if (!SDLC_SetSurfacePalette(GetOutputSurface(), SVidPalette.get())) {
			ErrSdl();
		}
	}
#endif
}

bool BlitFrame()
{
#ifdef __DREAMCAST__
	{
		// The frame is drawn doubled and centred into the 8-bit 640x480 frame (the videos are
		// 320 wide), with no video mode change. SDL cannot scale into an 8-bit surface.
		SDL_Surface *out = GetOutputSurface();
		const int width = static_cast<int>(SVidWidth);
		const int height = static_cast<int>(SVidHeight);
		const int scale = (width * 2 <= out->w && height * 2 <= out->h) ? 2 : 1;
		// with the chip: the frame as it is, the chip enlarges it
		if (width * scale <= out->w && height * scale <= out->h && dc::PresentVideoFrame(SVidFrameBuffer.get(), width, height, scale))
			return true;
		if (width * scale <= out->w && height * scale <= out->h) {
			auto *dstRow = static_cast<uint8_t *>(out->pixels) + ((out->h - height * scale) / 2) * out->pitch + (out->w - width * scale) / 2;
			const uint8_t *src = SVidFrameBuffer.get();
			for (int y = 0; y < height; y++) {
				if (scale == 2 && (reinterpret_cast<uintptr_t>(dstRow) & 3) == 0 && (width & 1) == 0) {
					// two source pixels make one 32-bit store
					auto *dst = reinterpret_cast<uint32_t *>(dstRow);
					for (int x = 0; x < width; x += 2) {
						const uint32_t a = src[x];
						const uint32_t b = src[x + 1];
						*dst++ = a * 0x0101U | (b * 0x0101U) << 16;
					}
					memcpy(dstRow + out->pitch, dstRow, static_cast<size_t>(width) * 2);
				} else if (scale == 2) {
					uint8_t *dst = dstRow;
					for (int x = 0; x < width; x++) {
						const uint8_t pixel = src[x];
						dst[0] = pixel;
						dst[1] = pixel;
						dst += 2;
					}
					memcpy(dstRow + out->pitch, dstRow, static_cast<size_t>(width) * 2);
				} else {
					memcpy(dstRow, src, static_cast<size_t>(width));
				}
				src += width;
				dstRow += out->pitch * scale;
			}
			RenderPresent();
			return true;
		}
	}
#endif
#ifndef USE_SDL1
	if (renderer != nullptr) {
		if (
#ifdef USE_SDL3
		    !SDL_BlitSurface(SVidSurface.get(), nullptr, GetOutputSurface(), nullptr)
#else
		    SDL_BlitSurface(SVidSurface.get(), nullptr, GetOutputSurface(), nullptr) <= -1
#endif
		) {
			Log("{}", SDL_GetError());
			return false;
		}
	} else
#endif
	{
		SDL_Surface *outputSurface = GetOutputSurface();
#ifdef USE_SDL1
		const bool isIndexedOutputFormat = SDLBackport_IsPixelFormatIndexed(outputSurface->format);
#else

#ifdef USE_SDL3
		const SDL_PixelFormat wndFormat = SDL_GetWindowPixelFormat(ghMainWnd);
#else
		const Uint32 wndFormat = SDL_GetWindowPixelFormat(ghMainWnd);
#endif
		const bool isIndexedOutputFormat = SDL_ISPIXELFORMAT_INDEXED(wndFormat);
#endif
		SDL_Rect outputRect;
		if (isIndexedOutputFormat) {
			// Cannot scale if the output format is indexed (8-bit palette).
			outputRect.w = static_cast<int>(SVidWidth);
			outputRect.h = static_cast<int>(SVidHeight);
		} else if (IsLandscapeFit(SVidWidth, SVidHeight, outputSurface->w, outputSurface->h)) {
			outputRect.w = outputSurface->w;
			outputRect.h = SVidHeight * outputSurface->w / SVidWidth;
		} else {
			outputRect.w = SVidWidth * outputSurface->h / SVidHeight;
			outputRect.h = outputSurface->h;
		}
		outputRect.x = (outputSurface->w - outputRect.w) / 2;
		outputRect.y = (outputSurface->h - outputRect.h) / 2;

		if (isIndexedOutputFormat
		    || outputSurface->w == static_cast<int>(SVidWidth)
		    || outputSurface->h == static_cast<int>(SVidHeight)) {
			if (
#ifdef USE_SDL3
			    SDL_BlitSurface(SVidSurface.get(), nullptr, outputSurface, &outputRect)
#else
			    SDL_BlitSurface(SVidSurface.get(), nullptr, outputSurface, &outputRect) <= -1
#endif
			) {
				ErrSdl();
			}
		} else {
			// The source surface is always 8-bit, and the output surface is never 8-bit in this branch.
			// We must convert to the output format before calling SDL_BlitScaled.
#ifdef USE_SDL1
			SDLSurfaceUniquePtr converted = SDLWrap::ConvertSurface(SVidSurface.get(), ghMainWnd->format, 0);
#else
			SDLSurfaceUniquePtr converted = SDLWrap::ConvertSurfaceFormat(SVidSurface.get(), wndFormat, 0);
#endif
			if (
#ifdef USE_SDL3
			    SDL_BlitSurfaceScaled(converted.get(), nullptr, outputSurface, &outputRect, SDL_SCALEMODE_LINEAR)
#else
			    SDL_BlitScaled(converted.get(), nullptr, outputSurface, &outputRect) <= -1
#endif
			) {
				Log("{}", SDL_GetError());
				return false;
			}
		}
	}

	RenderPresent();
	return true;
}

#if defined(USE_SDL3) && !defined(NOSOUND)
void SVidInitAudioStream(const SmackerAudioInfo &audioInfo)
{
	SVidAutoStreamEnabled = diablo_is_focused();
	SDL_AudioSpec srcSpec = {};
	srcSpec.channels = static_cast<int>(audioInfo.nChannels);
	srcSpec.freq = static_cast<int>(audioInfo.sampleRate);
	srcSpec.format = audioInfo.bitsPerSample == 8 ? SDL_AUDIO_U8 : SDL_AUDIO_S16LE;
	SVidAudioStream = SDL_CreateAudioStream(&srcSpec, /*dstSpec=*/&srcSpec);
	if (SVidAudioStream == nullptr) {
		LogError(LogCategory::Audio, "SDL_CreateAudioStream (from SVidPlayBegin): {}", SDL_GetError());
		SDL_ClearError();
		SVidAudioStream = nullptr;
		return;
	}
	if (!SDL_BindAudioStream(CurrentAudioDeviceId, SVidAudioStream)) {
		LogError(LogCategory::Audio, "SDL_BindAudioStream (from SVidPlayBegin): {}", SDL_GetError());
		SDL_ClearError();
		SDL_DestroyAudioStream(SVidAudioStream);
		SVidAudioStream = nullptr;
		return;
	}
	if (!SDL_SetAudioStreamGain(SVidAudioStream, GetVolume())) {
		LogWarn(LogCategory::Audio, "SDL_SetAudioStreamGain (from SVidPlayBegin): {}", SDL_GetError());
		SDL_ClearError();
	}
}
#endif

} // namespace

bool SVidPlayBegin(const char *filename, int flags)
{
	if ((flags & 0x10000) != 0 || (flags & 0x20000000) != 0) {
		return false;
	}

	SVidLoop = false;
	if ((flags & 0x40000) != 0)
		SVidLoop = true;
	// 0x8 // Non-interlaced
	// 0x200, 0x800 // Upscale video
	// 0x80000 // Center horizontally
	// 0x100000 // Disable video
	// 0x800000 // Edge detection
	// 0x200800 // Clear FB

	auto *videoStream = OpenAssetAsSdlRwOps(filename);
#ifdef __DREAMCAST__
	// A video is read a frame at a time by the thread that shows it: every 64 KB (less than
	// half a second of the Hellfire intro) the picture stood still while the drive fetched
	// the next stretch. The read-ahead thread used for music keeps over a second in hand.
	if (!dc::TestNoVideoReadAhead)
		videoStream = dc::WrapWithReadAhead(videoStream);
#endif
	SVidHandle = Smacker_Open(videoStream);
	if (!SVidHandle.isValid) {
		return false;
	}

#ifndef NOSOUND
	const bool enableAudio = (flags & 0x1000000) == 0;

	auto audioInfo = Smacker_GetAudioTrackDetails(SVidHandle, 0);
	LogVerbose(LogCategory::Audio, "SVid audio depth={} channels={} rate={}", audioInfo.bitsPerSample, audioInfo.nChannels, audioInfo.sampleRate);

	if (enableAudio && audioInfo.bitsPerSample != 0) {
		sound_stop(); // Stop in-progress music and sound effects

		SVidAudioDepth = audioInfo.bitsPerSample;
		SVidAudioBuffer = std::unique_ptr<int16_t[]> { new int16_t[audioInfo.idealBufferSize / 2] };

#ifndef USE_SDL3
		auto decoder = std::make_unique<PushAulibDecoder>(audioInfo.nChannels, audioInfo.sampleRate);
		SVidAudioDecoder = decoder.get();
		SVidAudioStream.emplace(/*rwops=*/nullptr, std::move(decoder), CreateAulibResampler(audioInfo.sampleRate), /*closeRw=*/false);
		SVidAudioStream->setVolume(GetVolume());
#endif

#ifdef USE_SDL3
		SVidInitAudioStream(audioInfo);
#else
		if (!diablo_is_focused())
			SVidMute();
		if (!SVidAudioStream->open()) {
			LogError(LogCategory::Audio, "Aulib::Stream::open (from SVidPlayBegin): {}", SDL_GetError());
			SVidAudioStream = std::nullopt;
			SVidAudioDecoder = nullptr;
		}
		if (!SVidAudioStream->play()) {
			LogError(LogCategory::Audio, "Aulib::Stream::play (from SVidPlayBegin): {}", SDL_GetError());
			SVidAudioStream = std::nullopt;
			SVidAudioDecoder = nullptr;
		}
#endif
	}
#endif

	// SMK format internally defines the frame rate as the frame duration
	// in either milliseconds or SMK time units (0.01ms). The library converts it
	// to FPS, which is always an integer, and here we convert it back to SMK time units.
	SVidFrameLength = 100000 / static_cast<uint32_t>(Smacker_GetFrameRate(SVidHandle));
	Smacker_GetFrameSize(SVidHandle, SVidWidth, SVidHeight);
#ifdef __DREAMCAST__
	std::printf("VIDEO %s %ux%u, %u frames a second\n", filename, static_cast<unsigned>(SVidWidth), static_cast<unsigned>(SVidHeight), static_cast<unsigned>(Smacker_GetFrameRate(SVidHandle)));
	SVidSoundCpuAtStart = SDL_DC_AudioCpuTime();
#endif

#ifndef USE_SDL1
	if (renderer != nullptr) {
		const int renderWidth = static_cast<int>(SVidWidth);
		const int renderHeight = static_cast<int>(SVidHeight);
		texture = SDLWrap::CreateTexture(renderer, DEVILUTIONX_DISPLAY_TEXTURE_FORMAT, SDL_TEXTUREACCESS_STREAMING, renderWidth, renderHeight);
		if (
#ifdef USE_SDL3
		    !SDL_SetRenderLogicalPresentation(renderer, renderWidth, renderHeight,
		        *GetOptions().Graphics.integerScaling ? SDL_LOGICAL_PRESENTATION_INTEGER_SCALE : SDL_LOGICAL_PRESENTATION_STRETCH)
#else
		    SDL_RenderSetLogicalSize(renderer, renderWidth, renderHeight) <= -1
#endif
		) {
			ErrSdl();
		}
	}
#if defined(DEVILUTIONX_DISPLAY_PIXELFORMAT) && DEVILUTIONX_DISPLAY_PIXELFORMAT == SDL_PIXELFORMAT_INDEX8
	else {
		const Size windowSize = { static_cast<int>(SVidWidth), static_cast<int>(SVidHeight) };
		SDL_DisplayMode nearestDisplayMode = GetNearestDisplayMode(windowSize, DEVILUTIONX_DISPLAY_PIXELFORMAT);
		if (SDL_SetWindowDisplayMode(ghMainWnd, &nearestDisplayMode) != 0) {
			ErrSdl();
		}
	}
#endif
#else
	TrySetVideoModeToSVidForSDL1();
#endif

	// Set the background to black.
	SDL_FillSurfaceRect(GetOutputSurface(), nullptr, 0x000000);

	// The buffer for the frame. It is not the same as the SDL surface because the SDL surface also has pitch padding.
	SVidFrameBuffer = std::unique_ptr<uint8_t[]> { new uint8_t[static_cast<size_t>(SVidWidth * SVidHeight)] };

	// Decode first frame.
	Smacker_GetNextFrame(SVidHandle);
	Smacker_GetFrame(SVidHandle, SVidFrameBuffer.get());

	// Create the surface from the frame buffer data.
	// It will be rendered in `SVidPlayContinue`, called immediately after this function.
	// Subsequents frames will also be copied to this surface.
	SVidSurface = SDLWrap::CreateRGBSurfaceWithFormatFrom(
	    reinterpret_cast<void *>(SVidFrameBuffer.get()),
	    static_cast<int>(SVidWidth),
	    static_cast<int>(SVidHeight),
	    8,
	    static_cast<int>(SVidWidth),
	    SDL_PIXELFORMAT_INDEX8);

	SVidPalette = SDLWrap::AllocPalette();
	UpdatePalette();

	SVidFrameEnd = GetTicksSmk() + SVidFrameLength;

	return true;
}

#ifdef __DREAMCAST__
/** Test aid (input script flag 64): every frame takes this much longer to decode. */
int dc_sim_slow_video_ms = 0;

/**
 * The stock pacing below draws a frame only when it is on schedule and never forgives a debt:
 * a video that starts late (the drive spinning up) or decodes slower than it should plays
 * to its end as one frozen picture without sound. That is what a real console showed. Here
 * every frame's sound is played, a frame is drawn at least every third time, and a debt of
 * more than a few frames is written off, so a slow video plays slowly but plays.
 */
bool SVidPlayContinueDreamcast()
{
	static int skippedInARow = 0;
	const uint32_t frameStartMs = SDL_GetTicks();
	dc::VideoFramesDecoded++;

	if (Smacker_DidPaletteChange(SVidHandle)) {
		UpdatePalette();
	}

#ifndef NOSOUND
	if (ShouldPushAudioData()) {
		std::int16_t *buf = SVidAudioBuffer.get();
		const auto len = Smacker_GetAudioData(SVidHandle, 0, buf);
		if (dc::VideoChecksumWanted) {
			const auto *p = reinterpret_cast<const uint8_t *>(buf);
			for (size_t i = 0; i < len; i++)
				dc::VideoChecksum = (dc::VideoChecksum ^ p[i]) * 16777619U;
		}
		if (SVidAudioDepth == 16) {
			SVidAudioDecoder->PushSamples(buf, len / 2);
		} else {
			SVidAudioDecoder->PushSamples(reinterpret_cast<const std::uint8_t *>(buf), len);
		}
	}
#endif

	uint64_t now = GetTicksSmk();
	if (now >= SVidFrameEnd + 4 * SVidFrameLength)
		SVidFrameEnd = now; // too far behind to catch up: carry on from here
	if (now < SVidFrameEnd || skippedInARow >= 2) {
		skippedInARow = 0;
		dc::VideoFramesDrawn++;
		const uint64_t showStart = timer_us_gettime64();
		if (!BlitFrame())
			return false;
		dc::VideoShowUs += timer_us_gettime64() - showStart;
	} else {
		skippedInARow++;
	}

	// The next frame is decoded now and then waits for its time, so that it is shown on time
	// whatever it cost to decode. (Waiting first and decoding after, as before, showed each
	// frame late by its own decoding time, which changes from frame to frame: the picture
	// moved unevenly.)
	const uint64_t nextAt = SVidFrameEnd; // (the next frame's time: loading it moves SVidFrameEnd on)
	if (dc_sim_slow_video_ms > 0)
		SDL_Delay(static_cast<Uint32>(dc_sim_slow_video_ms));
	const uint64_t decodeStart = timer_us_gettime64();
	const bool more = SVidLoadNextFrame();
	dc::VideoDecodeUs += timer_us_gettime64() - decodeStart;
	if (dc::VideoChecksumWanted) {
		const uint8_t *p = SVidFrameBuffer.get();
		for (size_t i = 0, n = static_cast<size_t>(SVidWidth) * SVidHeight; i < n; i++)
			dc::VideoChecksum = (dc::VideoChecksum ^ p[i]) * 16777619U;
	}
	const uint32_t tookMs = SDL_GetTicks() - frameStartMs;
	dc::VideoMs += tookMs;

	now = GetTicksSmk();
	if (now < nextAt)
		SDL_Delay(static_cast<uint32_t>(TimeSmkToMs(nextAt - now)));
	// (how late the wait ended, for the VIDEO line)
	now = GetTicksSmk();
	if (now > nextAt && now < nextAt + 4 * SVidFrameLength)
		dc::VideoLateUs += (now - nextAt) * 10;
	return more;
}
#endif

bool SVidPlayContinue()
{
#ifdef __DREAMCAST__
	return SVidPlayContinueDreamcast();
#endif
	if (Smacker_DidPaletteChange(SVidHandle)) {
		UpdatePalette();
	}

	if (GetTicksSmk() >= SVidFrameEnd) {
#if defined(USE_SDL3) && !defined(NOSOUND)
		if (ShouldPushAudioData()) SDL_ClearAudioStream(SVidAudioStream);
#endif
		return SVidLoadNextFrame(); // Skip video and audio if the system is to slow
	}

#ifndef NOSOUND
	if (ShouldPushAudioData()) {
		std::int16_t *buf = SVidAudioBuffer.get();
		const auto len = Smacker_GetAudioData(SVidHandle, 0, buf);
#ifdef USE_SDL3
		if (!SDL_PutAudioStreamData(SVidAudioStream, buf, static_cast<int>(len))) {
			LogError(LogCategory::Audio, "SDL_PutAudioStreamData (from SVidPlayContinue): {}", SDL_GetError());
			SDL_ClearError();
			SDL_DestroyAudioStream(SVidAudioStream);
			SVidAudioStream = nullptr;
		}
#else
		if (SVidAudioDepth == 16) {
			SVidAudioDecoder->PushSamples(buf, len / 2);
		} else {
			SVidAudioDecoder->PushSamples(reinterpret_cast<const std::uint8_t *>(buf), len);
		}
#endif
	}
#endif

	if (GetTicksSmk() >= SVidFrameEnd) {
		return SVidLoadNextFrame(); // Skip video if the system is to slow
	}

	if (!BlitFrame())
		return false;

	const uint64_t now = GetTicksSmk();
	if (now < SVidFrameEnd) {
		SDL_Delay(static_cast<Uint32>(TimeSmkToMs(SVidFrameEnd - now))); // wait with next frame if the system is too fast
	}

	return SVidLoadNextFrame();
}

void SVidPlayEnd()
{
#ifdef __DREAMCAST__
	dc::VideoSoundUs += (SDL_DC_AudioCpuTime() - SVidSoundCpuAtStart) / 1000;
#endif
#ifndef NOSOUND
	if (SVidAudioStream) {
#ifdef USE_SDL3
		SDL_DestroyAudioStream(SVidAudioStream);
		SVidAudioStream = nullptr;
#else
		SVidAudioStream = std::nullopt;
		SVidAudioDecoder = nullptr;
#endif
		SVidAudioBuffer = nullptr;
	}
#endif

	if (SVidHandle.isValid)
		Smacker_Close(SVidHandle);

	SVidPalette = nullptr;
	SVidSurface = nullptr;
	SVidFrameBuffer = nullptr;

#ifndef USE_SDL1
	if (renderer != nullptr) {
		texture = SDLWrap::CreateTexture(renderer, DEVILUTIONX_DISPLAY_TEXTURE_FORMAT, SDL_TEXTUREACCESS_STREAMING, gnScreenWidth, gnScreenHeight);
		if (
#ifdef USE_SDL3
		    !SDL_SetRenderLogicalPresentation(renderer, gnScreenWidth, gnScreenHeight,
		        *GetOptions().Graphics.integerScaling ? SDL_LOGICAL_PRESENTATION_INTEGER_SCALE : SDL_LOGICAL_PRESENTATION_STRETCH)
#else
		    SDL_RenderSetLogicalSize(renderer, gnScreenWidth, gnScreenHeight) <= -1
#endif
		) {
			ErrSdl();
		}
	}
#if defined(DEVILUTIONX_DISPLAY_PIXELFORMAT) && DEVILUTIONX_DISPLAY_PIXELFORMAT == SDL_PIXELFORMAT_INDEX8
	else {
		const Size windowSize = { static_cast<int>(gnScreenWidth), static_cast<int>(gnScreenHeight) };
		SDL_DisplayMode nearestDisplayMode = GetNearestDisplayMode(windowSize, DEVILUTIONX_DISPLAY_PIXELFORMAT);
		if (SDL_SetWindowDisplayMode(ghMainWnd, &nearestDisplayMode) != 0) {
			ErrSdl();
		}
	}
#endif
#else
	if (IsSVidVideoMode) {
		SetVideoModeToPrimary(IsFullScreen(), gnScreenWidth, gnScreenHeight);
		IsSVidVideoMode = false;
	}
#endif
}

void SVidMute()
{
#ifndef NOSOUND
#ifdef USE_SDL3
	SVidAutoStreamEnabled = false;
#else
	if (SVidAudioStream)
		SVidAudioStream->mute();
#endif
#endif
}

void SVidUnmute()
{
#ifndef NOSOUND
#ifdef USE_SDL3
	if (SVidAudioStream != nullptr) SVidAutoStreamEnabled = true;
#else
	if (SVidAudioStream)
		SVidAudioStream->unmute();
#endif
#endif
}

} // namespace devilution
