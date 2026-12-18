// license:GPLv3+

#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

struct ma_engine;
struct ma_sound;
struct vpx_node;

namespace VPX
{

class AudioPlayer;
class SpatialAudioSource;
struct vpx_stream_data_source;

// Plugin audio stream (PinMAME, PUP, AltSound, ...) rendered through the backglass
// miniaudio engine: the enqueued buffers are exposed as a custom data source
// feeding a sound, so the stream goes through the same mixing path as the other
// backglass sounds, including spatial (binaural) rendering in VR.
class AudioStreamPlayer
{
public:
   static std::unique_ptr<AudioStreamPlayer> Create(const AudioPlayer* audioPlayer, int frequency, int channels, bool isFloat);
   ~AudioStreamPlayer();

   void Enqueue(const uint8_t* buffer, int length);
   void FlushStream(); // Mark the stream as ended: queued data still plays out, then the sound stops
   // Detaches the stream's nodes from its engine while the engine is still alive. Must be called before
   // the engine is uninitialized, as external holders may keep this object alive past its engine's death.
   // The object stays valid afterwards but is silent and reports IsFinished().
   void DetachFromEngine();
   bool IsFinished() const; // Whether a flushed stream has played out (a live stream never ends, underruns play silence)
   int GetQueuedSize() const;
   void SetName(string name) { m_name = std::move(name); }
   // Format of the enqueued data, fixed at creation
   uint32_t GetFrequency() const { return m_frequency; }
   uint32_t GetChannels() const { return m_channels; }
   bool IsFloat() const { return m_isFloat; }
   void SetStreamVolume(const float volume);
   void SetMainVolume(const float volume);

private:
   friend struct vpx_stream_data_source;
   AudioStreamPlayer() = default;
   uint64_t ReadFrames(float* out, uint64_t frameCount); // Called by the embedded data source on the audio thread
   void ApplyVolume();

   std::unique_ptr<vpx_stream_data_source> m_dataSource;
   std::unique_ptr<ma_sound> m_sound;
   std::unique_ptr<SpatialAudioSource> m_spatialSource;
   std::unique_ptr<vpx_node> m_vpxMixNode; // Channel mixing node honoring the backglass output mode, used when spatial audio is disabled

   // Ring buffer of interleaved float frames, written by Enqueue (game/plugin
   // thread) and read by the audio thread through the data source
   mutable std::mutex m_mutex;
   std::vector<float> m_buffer;
   uint64_t m_writeIdx = 0;
   uint64_t m_readIdx = 0;
   size_t m_capFrames = 0;

   // Latency control of a live stream. The source and the audio device run on unrelated clocks, and the source is
   // delivered in bursts from the game thread, so the queue is held around a target level: playback starts (and
   // restarts after an underrun) once the target is queued, and an excess is played out without dropping any sound:
   // near-silent passages are shortened, and the rest is read up to 2% faster (1% slower below the target).
   size_t m_targetFrames = 0; // 0 disables latency control (play whatever is queued)
   bool m_primed = false;
   double m_readFrac = 0.; // Fractional read position between m_readIdx and m_readIdx + 1
   double m_avgQueued = 0.; // Smoothed queue level, in frames
   // Statistics, reported from Enqueue (game thread)
   bool m_logStats = false;
   uint64_t m_underruns = 0, m_underrunFrames = 0, m_trims = 0, m_trimmedFrames = 0;
   uint64_t m_statReads = 0, m_statMin = UINT64_MAX, m_statMax = 0, m_statEnqueued = 0, m_statLastTick = 0;
   double m_statSum = 0., m_statRatio = 1.;

   uint32_t m_frequency = 0;
   uint32_t m_channels = 0;
   bool m_isFloat = false;
   std::atomic<bool> m_eof { false };
   float m_mainVolume = 1.f;
   float m_streamVolume = 1.f;
   string m_name;
};

}
