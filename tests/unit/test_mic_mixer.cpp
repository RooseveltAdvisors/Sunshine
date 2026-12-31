/**
 * @file tests/unit/test_mic_mixer.cpp
 * @brief Test src/mic_mixer.*.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <numbers>
#include <optional>
#include <vector>

// lib includes
#include <opus/opus.h>

// local includes
#include <src/mic_mixer.h>

namespace {
  constexpr int client_sample_rate = 48000;  ///< Sample rate of the client microphone stream.
  constexpr int client_frame_samples = 960;  ///< Samples in one 20 ms client microphone frame.

  /**
   * @brief One Opus packet as a client sends it.
   */
  using packet_t = std::vector<std::uint8_t>;

  /**
   * @brief One mono PCM frame.
   */
  using frame_t = std::vector<std::int16_t>;

  /**
   * @brief Encode consecutive 20 ms frames of a sine tone, as a client microphone does.
   *
   * @param frequency Tone frequency in hertz.
   * @param frame_count Number of frames to encode.
   * @return One Opus packet per frame, or no packets when the encoder fails.
   */
  std::vector<packet_t> encode_tone(double frequency, std::size_t frame_count) {
    int error = OPUS_OK;
    const std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder {
      opus_encoder_create(client_sample_rate, 1, OPUS_APPLICATION_AUDIO, &error),
      &opus_encoder_destroy
    };
    if (!encoder || error != OPUS_OK) {
      ADD_FAILURE() << "opus_encoder_create failed: " << error;
      return {};
    }

    std::vector<packet_t> packets;
    frame_t pcm(client_frame_samples);
    for (std::size_t frame = 0; frame < frame_count; ++frame) {
      for (std::size_t sample = 0; sample < pcm.size(); ++sample) {
        const auto seconds = static_cast<double>(frame * pcm.size() + sample) / client_sample_rate;
        pcm[sample] = static_cast<std::int16_t>(8000.0 * std::sin(2.0 * std::numbers::pi * frequency * seconds));
      }

      packet_t packet(4000);
      const auto size = opus_encode(encoder.get(), pcm.data(), client_frame_samples, packet.data(), static_cast<opus_int32>(packet.size()));
      if (size <= 0) {
        ADD_FAILURE() << "opus_encode failed: " << size;
        return {};
      }
      packet.resize(static_cast<std::size_t>(size));
      packets.push_back(std::move(packet));
    }
    return packets;
  }

  /**
   * @brief Decode one source's packets with a fresh decoder, independently of the mixer.
   *
   * @param packets Packets in playout order. A null entry is a lost packet, which the decoder conceals.
   * @return One PCM frame per entry, or no frames when the decoder fails.
   */
  std::vector<frame_t> reference_decode(const std::vector<const packet_t *> &packets) {
    int error = OPUS_OK;
    const std::unique_ptr<OpusDecoder, decltype(&opus_decoder_destroy)> decoder {
      opus_decoder_create(client_sample_rate, 1, &error),
      &opus_decoder_destroy
    };
    if (!decoder || error != OPUS_OK) {
      ADD_FAILURE() << "opus_decoder_create failed: " << error;
      return {};
    }

    std::vector<frame_t> frames;
    for (const auto *packet : packets) {
      frame_t frame(client_frame_samples);
      const auto samples = opus_decode(
        decoder.get(),
        packet ? packet->data() : nullptr,
        packet ? static_cast<opus_int32>(packet->size()) : 0,
        frame.data(),
        client_frame_samples,
        0
      );
      if (samples != client_frame_samples) {
        ADD_FAILURE() << "opus_decode failed: " << samples;
        return {};
      }
      frames.push_back(std::move(frame));
    }
    return frames;
  }

  /**
   * @brief Queue a packet that carries no sender timestamp.
   *
   * @param mixer Mixer under test.
   * @param source Source that sent the packet.
   * @param packet Opus packet.
   * @param sequence_number RTP sequence number of the packet.
   * @return Whether the mixer queued the packet.
   */
  bool push(mic_mixer::mixer_t &mixer, mic_mixer::source_id_t source, const packet_t &packet, std::uint16_t sequence_number) {
    return mixer.push_packet(source, packet.data(), packet.size(), sequence_number, std::nullopt);
  }

  /**
   * @brief Mix the next frames.
   *
   * @param mixer Mixer under test.
   * @param count Number of frames to mix.
   * @return One entry per frame, empty when no source had audio for that frame.
   */
  std::vector<std::optional<frame_t>> mix(mic_mixer::mixer_t &mixer, std::size_t count) {
    std::vector<std::optional<frame_t>> frames;
    for (std::size_t frame = 0; frame < count; ++frame) {
      frames.push_back(mixer.mix_next_frame());
    }
    return frames;
  }
}  // namespace

/**
 * @brief Packets that arrive out of order across the sequence number wrap play in sequence order after the jitter delay.
 */
TEST(MicMixerTest, PlaysReorderedPacketsInSequenceOrderAcrossTheSequenceWrap) {
  const auto packets = encode_tone(440.0, 4);
  ASSERT_EQ(packets.size(), 4U);
  mic_mixer::mixer_t mixer;
  ASSERT_TRUE(mixer.add_source(1));

  // Packet i carries sequence number 0xFFFE + i, so the last two wrap to 0x0000 and 0x0001.
  for (const std::size_t index : {0U, 2U, 1U, 3U}) {
    const auto sequence_number = static_cast<std::uint16_t>(0xFFFE + index);
    const auto timestamp_ms = static_cast<std::uint32_t>(1000 + 20 * index);
    ASSERT_TRUE(mixer.push_packet(1, packets[index].data(), packets[index].size(), sequence_number, timestamp_ms)) << index;
  }

  const auto mixed = mix(mixer, mic_mixer::jitter_buffer_frames + packets.size());
  for (std::size_t frame = 0; frame < mic_mixer::jitter_buffer_frames; ++frame) {
    EXPECT_FALSE(mixed[frame].has_value()) << frame;
  }
  const auto expected = reference_decode({&packets[0], &packets[1], &packets[2], &packets[3]});
  ASSERT_EQ(expected.size(), packets.size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    ASSERT_TRUE(mixed[mic_mixer::jitter_buffer_frames + index].has_value()) << index;
    EXPECT_EQ(*mixed[mic_mixer::jitter_buffer_frames + index], expected[index]) << index;
  }
}

/**
 * @brief A repeated packet is rejected and plays only once.
 */
TEST(MicMixerTest, RejectsRepeatedPackets) {
  const auto packets = encode_tone(440.0, 2);
  ASSERT_EQ(packets.size(), 2U);
  mic_mixer::mixer_t mixer;
  ASSERT_TRUE(mixer.add_source(1));

  ASSERT_TRUE(push(mixer, 1, packets[0], 10));
  ASSERT_TRUE(push(mixer, 1, packets[1], 11));
  EXPECT_FALSE(push(mixer, 1, packets[1], 11));
  EXPECT_FALSE(push(mixer, 1, packets[0], 10));

  // The frame after the last packet is concealment, not a second copy of a repeated packet.
  const auto expected = reference_decode({&packets[0], &packets[1], nullptr});
  ASSERT_EQ(expected.size(), 3U);
  const auto mixed = mix(mixer, mic_mixer::jitter_buffer_frames + expected.size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    ASSERT_TRUE(mixed[mic_mixer::jitter_buffer_frames + index].has_value()) << index;
    EXPECT_EQ(*mixed[mic_mixer::jitter_buffer_frames + index], expected[index]) << index;
  }
}

/**
 * @brief Two clients' microphones decode independently and play as the average of both.
 */
TEST(MicMixerTest, AveragesIndependentlyDecodedSources) {
  constexpr std::size_t frame_count = 3;
  const auto low = encode_tone(440.0, frame_count);
  const auto high = encode_tone(1250.0, frame_count);
  ASSERT_EQ(low.size(), frame_count);
  ASSERT_EQ(high.size(), frame_count);
  mic_mixer::mixer_t mixer;
  ASSERT_TRUE(mixer.add_source(1));
  ASSERT_TRUE(mixer.add_source(2));
  for (std::size_t index = 0; index < frame_count; ++index) {
    ASSERT_TRUE(push(mixer, 1, low[index], static_cast<std::uint16_t>(100 + index)));
    ASSERT_TRUE(push(mixer, 2, high[index], static_cast<std::uint16_t>(5000 + index)));
  }

  const auto expected_low = reference_decode({&low[0], &low[1], &low[2]});
  const auto expected_high = reference_decode({&high[0], &high[1], &high[2]});
  ASSERT_EQ(expected_low.size(), frame_count);
  ASSERT_EQ(expected_high.size(), frame_count);
  const auto mixed = mix(mixer, mic_mixer::jitter_buffer_frames + frame_count);
  for (std::size_t index = 0; index < frame_count; ++index) {
    const auto &frame = mixed[mic_mixer::jitter_buffer_frames + index];
    ASSERT_TRUE(frame.has_value()) << index;
    ASSERT_EQ(frame->size(), expected_low[index].size());

    double max_error = 0.0;
    for (std::size_t sample = 0; sample < frame->size(); ++sample) {
      const auto average = (expected_low[index][sample] + expected_high[index][sample]) / 2.0;
      max_error = std::max(max_error, std::abs((*frame)[sample] - average));
    }
    EXPECT_LE(max_error, 0.5) << index;
  }
}

/**
 * @brief When a burst overfills a source's queue, the packet furthest from playout is the one dropped.
 */
TEST(MicMixerTest, OverflowDropsThePacketFurthestFromPlayout) {
  const auto packets = encode_tone(440.0, 16);
  ASSERT_EQ(packets.size(), 16U);
  mic_mixer::mixer_t mixer;
  ASSERT_TRUE(mixer.add_source(1));

  // Packet i carries sequence number i. Packet 1 is held back while the packets after it fill the queue.
  ASSERT_TRUE(push(mixer, 1, packets[0], 0));
  std::size_t rejected = 2;
  while (rejected < packets.size() && push(mixer, 1, packets[rejected], static_cast<std::uint16_t>(rejected))) {
    ++rejected;
  }
  ASSERT_LT(rejected, packets.size()) << "the queue never filled";

  // The held-back packet is closer to playout than the newest queued packet, so it takes that packet's place.
  ASSERT_TRUE(push(mixer, 1, packets[1], 1));

  std::vector<const packet_t *> played;
  for (std::size_t index = 0; index + 1 < rejected; ++index) {
    played.push_back(&packets[index]);
  }
  played.push_back(nullptr);
  const auto expected = reference_decode(played);
  ASSERT_EQ(expected.size(), played.size());
  const auto mixed = mix(mixer, mic_mixer::jitter_buffer_frames + expected.size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    ASSERT_TRUE(mixed[mic_mixer::jitter_buffer_frames + index].has_value()) << index;
    EXPECT_EQ(*mixed[mic_mixer::jitter_buffer_frames + index], expected[index]) << index;
  }
}

/**
 * @brief After a playout stall, skipping the missed frames resumes playout with the audio that is due now.
 */
TEST(MicMixerTest, SkippingMissedFramesResumesWithTheCurrentFrame) {
  const auto packets = encode_tone(440.0, 4);
  ASSERT_EQ(packets.size(), 4U);
  mic_mixer::mixer_t mixer;
  ASSERT_TRUE(mixer.add_source(1));
  for (std::size_t index = 0; index < packets.size(); ++index) {
    ASSERT_TRUE(push(mixer, 1, packets[index], static_cast<std::uint16_t>(index)));
  }

  // The stall covers the jitter delay and the playout time of the first two packets.
  mixer.skip_playout_frames(mic_mixer::jitter_buffer_frames + 2);

  const auto expected = reference_decode({&packets[2], &packets[3]});
  ASSERT_EQ(expected.size(), 2U);
  const auto mixed = mix(mixer, expected.size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    ASSERT_TRUE(mixed[index].has_value()) << index;
    EXPECT_EQ(*mixed[index], expected[index]) << index;
  }
}

/**
 * @brief A wake a whole frame late drops the missed slot and writes only the frame due now.
 * @details Intent: the mix clock change, "a late wake skips the missed slot instead of writing one frame late".
 */
TEST(MicMixerTest, LateWakeSkipsTheMissedSlotAndMixesOnlyTheFrameDue) {
  using namespace std::chrono_literals;
  const auto packets = encode_tone(440.0, 4);
  ASSERT_EQ(packets.size(), 4U);
  mic_mixer::mixer_t mixer;
  ASSERT_TRUE(mixer.add_source(1));
  for (std::size_t index = 0; index < packets.size(); ++index) {
    ASSERT_TRUE(push(mixer, 1, packets[index], static_cast<std::uint16_t>(index)));
  }

  // Two slots of jitter delay, then the first packet, each on time.
  const std::chrono::steady_clock::time_point start {};
  auto deadline = start;
  EXPECT_FALSE(mixer.mix_due_frame(deadline, start));
  EXPECT_FALSE(mixer.mix_due_frame(deadline, start + 20ms));
  ASSERT_TRUE(mixer.mix_due_frame(deadline, start + 40ms));

  // The slot due at 60 ms, which carries the second packet, is missed.
  const auto resumed = mixer.mix_due_frame(deadline, start + 80ms);
  EXPECT_EQ(deadline, start + 100ms);
  EXPECT_FALSE(mixer.mix_due_frame(deadline, start + 80ms));
  const auto following = mixer.mix_due_frame(deadline, start + 100ms);

  // Skipping resets the decoder, so playout restarts at the third packet.
  const auto expected = reference_decode({&packets[2], &packets[3]});
  ASSERT_EQ(expected.size(), 2U);
  ASSERT_TRUE(resumed.has_value());
  EXPECT_EQ(*resumed, expected[0]);
  ASSERT_TRUE(following.has_value());
  EXPECT_EQ(*following, expected[1]);
}

/**
 * @brief A wake under one frame late mixes its slot and keeps the deadline on the 20 ms grid.
 * @details Intent: the mix clock change mixes on a deadline, so wake jitter must not delay later frames.
 */
TEST(MicMixerTest, SlightlyLateWakeKeepsTheDeadlineGrid) {
  using namespace std::chrono_literals;
  const auto packets = encode_tone(440.0, 2);
  ASSERT_EQ(packets.size(), 2U);
  mic_mixer::mixer_t mixer;
  ASSERT_TRUE(mixer.add_source(1));
  ASSERT_TRUE(push(mixer, 1, packets[0], 0));
  ASSERT_TRUE(push(mixer, 1, packets[1], 1));
  mixer.skip_playout_frames(mic_mixer::jitter_buffer_frames);

  const std::chrono::steady_clock::time_point start {};
  auto deadline = start;
  const auto first = mixer.mix_due_frame(deadline, start + 19ms);
  EXPECT_EQ(deadline, start + 20ms);
  EXPECT_FALSE(mixer.mix_due_frame(deadline, start + 19ms));
  EXPECT_EQ(deadline, start + 20ms);
  const auto second = mixer.mix_due_frame(deadline, start + 39ms);
  EXPECT_EQ(deadline, start + 40ms);

  const auto expected = reference_decode({&packets[0], &packets[1]});
  ASSERT_EQ(expected.size(), 2U);
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(*first, expected[0]);
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(*second, expected[1]);
}

/**
 * @brief Every short sequence of wakes leaves the next deadline on the fixed 20 ms grid, just after the wake.
 * @details Intent: the mix clock change mixes on a deadline, so wake lateness never moves the slots. Covers every
 * three wakes spaced 0 to 60 whole milliseconds apart. It observes only the deadline; the example tests above
 * check which frame plays.
 */
TEST(MicMixerTest, EveryShortWakeSequenceLeavesTheNextSlotAfterTheWake) {
  using std::chrono::milliseconds;
  constexpr int longest_gap_ms = 60;
  mic_mixer::mixer_t mixer;
  const std::chrono::steady_clock::time_point start {};

  for (int first = 0; first <= longest_gap_ms; ++first) {
    for (int second = 0; second <= longest_gap_ms; ++second) {
      for (int third = 0; third <= longest_gap_ms; ++third) {
        auto deadline = start;
        int wake_ms = 0;
        int due_ms = 0;
        for (const int gap : {first, second, third}) {
          wake_ms += gap;
          if (wake_ms >= due_ms) {
            due_ms = (wake_ms / 20 + 1) * 20;
          }
          mixer.mix_due_frame(deadline, start + milliseconds {wake_ms});
          ASSERT_EQ(deadline, start + milliseconds {due_ms}) << "gaps " << first << ", " << second << ", " << third;
        }
      }
    }
  }
}
