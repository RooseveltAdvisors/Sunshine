/**
 * @file src/mic_mixer.h
 * @brief Per-session Opus decoding and host microphone mixing.
 */
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace mic_mixer {
  using source_id_t = std::uint32_t;  ///< Launch session identifier for an independent decoder.

  constexpr std::uint32_t sample_rate = 48000;  ///< Opus decoding and PCM output rate in hertz.
  constexpr std::size_t frame_samples = sample_rate / 50;  ///< Samples per 20 ms mono frame.
  constexpr std::size_t jitter_buffer_frames = 2;  ///< Initial playout delay in frames.
  constexpr std::chrono::milliseconds frame_period {1000 * frame_samples / sample_rate};  ///< Playout time of one frame.

  /**
   * @brief Check whether an Opus packet reports a 20 ms duration at the mixer sample rate.
   * @param data Packet bytes; full decoding is deferred until playout.
   * @param size Packet size in bytes.
   * @return True when the packet reports exactly frame_samples samples.
   */
  bool
  is_valid_opus_packet(const std::uint8_t *data, std::size_t size);

  /**
   * @brief Decode independent client streams and average their active mono frames.
   * @details Calls must be serialized by the microphone receive thread; the mixer has no internal synchronization.
   */
  class mixer_t {
  public:
    /**
     * @brief Create an empty mixer with its playout clock at zero.
     */
    mixer_t();
    /**
     * @brief Release all source decoders and queued packets.
     */
    ~mixer_t();

    mixer_t(const mixer_t &) = delete;
    mixer_t &operator=(const mixer_t &) = delete;

    /**
     * @brief Add an independently decoded microphone source.
     * @param source_id Launch session identifier.
     * @return True if the source exists or its decoder was created, false on decoder failure.
     */
    bool
    add_source(source_id_t source_id);

    /**
     * @brief Remove every microphone source and reset the playout clock.
     */
    void
    clear();

    /**
     * @brief Queue one Opus packet for a source's playout timeline.
     * @param source_id Previously added source identifier.
     * @param data Encoded Opus packet bytes, copied when queued.
     * @param size Packet size in bytes.
     * @param sequence_number Wrapping packet sequence number.
     * @param timestamp_ms Optional wrapping client timestamp in milliseconds.
     * @return True if the packet was retained for playout, false if rejected or dropped.
     */
    bool
    push_packet(
      source_id_t source_id,
      const std::uint8_t *data,
      std::size_t size,
      std::uint16_t sequence_number,
      std::optional<std::uint32_t> timestamp_ms
    );

    /**
     * @brief Advance one frame and mix decoded audio, including bounded packet-loss concealment.
     * @return A mono PCM frame, or an empty optional when no source contributes decoded samples.
     */
    std::optional<std::vector<std::int16_t>>
    mix_next_frame();

    /**
     * @brief Advance the playout clock without decoding missed frames.
     * @param frame_count Frames to skip, discarding expired packets and resetting decoder state when nonzero.
     */
    void
    skip_playout_frames(std::size_t frame_count);

    /**
     * @brief Mix the frame due now, skipping the slots that a late wake missed.
     * @details Writing a missed slot late would not fill the gap the output already played.
     * @param deadline Time the next frame is due. When a frame is due, it moves to the first later slot.
     * @param now Current time.
     * @return The mixed frame, or an empty optional when none is due or no source contributes decoded samples.
     */
    std::optional<std::vector<std::int16_t>>
      mix_due_frame(std::chrono::steady_clock::time_point &deadline, std::chrono::steady_clock::time_point now);

  private:
    struct impl_t;
    std::unique_ptr<impl_t> impl_;
  };
}  // namespace mic_mixer
