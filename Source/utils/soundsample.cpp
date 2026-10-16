#include "utils/soundsample.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <string_view>
#include <utility>

#ifdef USE_SDL3
#include <SDL3/SDL_error.h>
#include <SDL3/SDL_iostream.h>
#else
#include <Aulib/DecoderDrmp3.h>
#include <Aulib/DecoderDrwav.h>
#ifdef DEVILUTIONX_FLAC_AUDIO
#include <Aulib/DecoderDrflac.h>
#endif
#include <Aulib/Stream.h>

#include <SDL.h>
#ifdef USE_SDL1
#include "utils/sdl2_to_1_2_backports.h"
#else
#include "utils/sdl2_backports.h"
#endif
#include "utils/aulib.hpp"
#endif

#include "engine/assets.hpp"
#ifdef __DREAMCAST__
#include "platform/dreamcast/dc_stream_buffer.hpp"
#endif
#include "options.h"
#include "utils/log.hpp"
#include "utils/math.h"
#include "utils/stubs.h"

namespace devilution {

namespace {

constexpr float LogBase = 10.0;

/**
 * Scaling factor for attenuating volume.
 * Picked so that a volume change of -10 dB results in half perceived loudness.
 * VolumeScale = -1000 / log(0.5)
 */
constexpr float VolumeScale = 3321.9281F;

/**
 * Min and max volume range, in millibel.
 * -100 dB (muted) to 0 dB (max. loudness).
 */
constexpr float MillibelMin = -10000.F;
constexpr float MillibelMax = 0.F;

/**
 * Stereo separation factor for left/right speaker panning. Lower values increase separation, moving
 * sounds further left/right, while higher values will pull sounds more towards the middle, reducing separation.
 * Current value is tuned to have ~2:1 mix for sounds that happen on the edge of a 640x480 screen.
 */
constexpr float StereoSeparation = 6000.F;

#ifndef USE_SDL3
float PanLogToLinear(int logPan)
{
	if (logPan == 0)
		return 0;

	auto factor = std::pow(LogBase, static_cast<float>(-std::abs(logPan)) / StereoSeparation);

	return copysign(1.F - factor, static_cast<float>(logPan));
}

std::unique_ptr<Aulib::Decoder> CreateDecoder(bool isMp3, bool isFlac)
{
	if (isMp3)
		return std::make_unique<Aulib::DecoderDrmp3>();
#ifdef DEVILUTIONX_FLAC_AUDIO
	if (isFlac)
		return std::make_unique<Aulib::DecoderDrflac>();
#else
	(void)isFlac;
#endif
	return std::make_unique<Aulib::DecoderDrwav>();
}

/** FLAC files are recognised by name when streamed from a file... */
bool HasFlacExtension(std::string_view path)
{
	return path.size() > 5 && path.substr(path.size() - 5) == ".flac";
}

/** ...and by their first four bytes when the whole file is in memory. */
bool HasFlacSignature(const std::uint8_t *data, std::size_t size)
{
	return size >= 4 && data[0] == 'f' && data[1] == 'L' && data[2] == 'a' && data[3] == 'C';
}

std::unique_ptr<Aulib::Stream> CreateStream(SDL_IOStream *handle, bool isMp3, bool isFlac = false)
{
	auto decoder = CreateDecoder(isMp3, isFlac);
	if (!decoder->open(handle)) // open for `getRate`
		return nullptr;
	auto resampler = CreateAulibResampler(decoder->getRate());
	return std::make_unique<Aulib::Stream>(handle, std::move(decoder), std::move(resampler), /*closeRw=*/true);
}

/**
 * @brief Converts log volume passed in into linear volume.
 * @param logVolume Logarithmic volume in the range [logMin..logMax]
 * @param logMin Volume range minimum (usually ATTENUATION_MIN for game sounds and VOLUME_MIN for volume sliders)
 * @param logMax Volume range maximum (usually 0)
 * @return Linear volume in the range [0..1]
 */
float VolumeLogToLinear(int logVolume, int logMin, int logMax)
{
	const auto logScaled = math::Remap(static_cast<float>(logMin), static_cast<float>(logMax), MillibelMin, MillibelMax, static_cast<float>(logVolume));
	return std::pow(LogBase, logScaled / VolumeScale); // linVolume
}
#endif

} // namespace

///// SoundSample /////

#ifndef USE_SDL3
void SoundSample::SetFinishCallback(Aulib::Stream::Callback &&callback)
{
	if (stream_)
		stream_->setFinishCallback(std::forward<Aulib::Stream::Callback>(callback));
}
#endif

void SoundSample::Stop()
{
#ifdef __DREAMCAST__
	if (chip_.has())
		dc::ChipSoundStop(chip_.get());
#endif
#ifndef USE_SDL3
	if (stream_)
		stream_->stop();
#endif
}

#ifdef __DREAMCAST__
void SoundSample::Pause(int fadeMs)
{
	if (stream_)
		stream_->pause(std::chrono::milliseconds(fadeMs));
}

void SoundSample::Resume(int fadeMs)
{
	if (stream_)
		stream_->resume(std::chrono::milliseconds(fadeMs));
}
#endif

void SoundSample::Mute()
{
#ifndef USE_SDL3
	if (stream_)
		stream_->mute();
#endif
}

void SoundSample::Unmute()
{
#ifndef USE_SDL3
	if (stream_)
		stream_->unmute();
#endif
}

#ifdef __DREAMCAST__
void SoundSample::SetChip(dc::ChipSoundHandle &&chip)
{
#ifndef USE_SDL3
	stream_ = nullptr;
#endif
	file_data_ = nullptr;
	file_data_size_ = 0;
	isMp3_ = false;
	chip_ = std::move(chip);
}
#endif

void SoundSample::Release()
{
#ifdef __DREAMCAST__
	chip_.reset();
#endif
#ifndef USE_SDL3
	stream_ = nullptr;
#endif
	file_data_ = nullptr;
	file_data_size_ = 0;
}

/**
 * @brief Check if a the sound is being played atm
 */
bool SoundSample::IsPlaying()
{
#ifdef __DREAMCAST__
	if (chip_.has())
		return dc::ChipSoundIsPlaying(chip_.get());
#endif
#ifdef USE_SDL3
	return false;
#else
	return stream_ && stream_->isPlaying();
#endif
}

bool SoundSample::Play(int numIterations)
{
#ifdef __DREAMCAST__
	if (chip_.has()) {
		dc::ChipSoundPlay(chip_.get(), chipAttenuation_, chipPan_, numIterations == 0);
		return true;
	}
#endif
#ifdef USE_SDL3
	return false;
#else
	if (!stream_->play(numIterations)) {
		LogError(LogCategory::Audio, "Aulib::Stream::play (from SoundSample::Play): {}", SDL_GetError());
		return false;
	}
	return true;
#endif
}

int SoundSample::SetChunkStream(std::string filePath, bool isMp3, bool logErrors)
{
#ifdef USE_SDL3
	return 0;
#else
	SDL_IOStream *handle = OpenAssetAsSdlRwOps(filePath.c_str(), /*threadsafe=*/true);
	if (handle == nullptr) {
		if (logErrors)
			LogError(LogCategory::Audio, "OpenAsset failed (from SoundSample::SetChunkStream) for {}: {}", filePath, SDL_GetError());
		return -1;
	}
#ifdef __DREAMCAST__
	// The audio thread must never wait for the drive (dc_stream_buffer.hpp).
	handle = dc::WrapWithReadAhead(handle);
#endif
	file_path_ = std::move(filePath);
	isMp3_ = isMp3;
	stream_ = CreateStream(handle, isMp3, HasFlacExtension(file_path_));
	if (!stream_->open()) {
		stream_ = nullptr;
		if (logErrors)
			LogError(LogCategory::Audio, "Aulib::Stream::open (from SoundSample::SetChunkStream) for {}: {}", file_path_, SDL_GetError());
		return -1;
	}
	return 0;
#endif
}

int SoundSample::SetChunk(ArraySharedPtr<std::uint8_t> fileData, std::size_t dwBytes, bool isMp3)
{
#ifdef USE_SDL3
	return 0;
#else
	isMp3_ = isMp3;
	file_data_ = std::move(fileData);
	file_data_size_ = dwBytes;
	SDL_IOStream *buf = SDL_IOFromConstMem(file_data_.get(), static_cast<int>(dwBytes));
	if (buf == nullptr) {
		return -1;
	}

	stream_ = CreateStream(buf, isMp3_, HasFlacSignature(file_data_.get(), dwBytes));
	if (!stream_->open()) {
		stream_ = nullptr;
		file_data_ = nullptr;
		LogError(LogCategory::Audio, "Aulib::Stream::open (from SoundSample::SetChunk): {}", SDL_GetError());
		return -1;
	}
	return 0;
#endif
}

void SoundSample::SetVolume(int logVolume, int logMin, int logMax)
{
#ifdef __DREAMCAST__
	// VolumeLogToLinear's loudness as the chip's total level: millibels / 3321.9 is a power of
	// ten in amplitude, 20 * log10 of that in decibels, 0.375 dB a step
	const float millibels = math::Remap(static_cast<float>(logMin), static_cast<float>(logMax), MillibelMin, MillibelMax, static_cast<float>(logVolume));
	chipAttenuation_ = std::clamp(static_cast<int>(-millibels * (20.F / VolumeScale / 0.375F) + 0.5F), 0, 255);
#endif
#ifndef USE_SDL3
	if (stream_)
		stream_->setVolume(VolumeLogToLinear(logVolume, logMin, logMax));
#endif
}

void SoundSample::SetStereoPosition(int logPan)
{
#ifdef __DREAMCAST__
	// the far side PanLogToLinear's way: |logPan| / 300 dB down; the chip pans in 3 dB steps
	const int steps = std::min((std::abs(logPan) + 450) / 900, 15);
	chipPan_ = logPan < 0 ? -steps : steps;
#endif
#ifndef USE_SDL3
	if (stream_)
		stream_->setStereoPosition(PanLogToLinear(logPan));
#endif
}

int SoundSample::GetLength() const
{
#ifdef __DREAMCAST__
	if (chip_.has())
		return dc::ChipSoundLengthMs(chip_.get());
#endif
#ifdef USE_SDL3
	return 0;
#else
	if (!stream_)
		return 0;
	return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(stream_->duration()).count());
#endif
}

} // namespace devilution
