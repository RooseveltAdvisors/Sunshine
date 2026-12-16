/**
 * @file tests/unit/test_stream.cpp
 * @brief Test src/stream.*
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// lib includes
#include <rs.h>

// local includes
#include <src/config.h>
#include <src/crypto.h>
#include <src/network.h>
#include <src/utility.h>

namespace stream {
  /**
   * @brief Decode a microphone packet through the production sender-selection boundary.
   * @param client_address Registered client address.
   * @param source_address Sender address.
   * @param ciphertext Packet encrypted with an all-zero key and IV.
   * @return Decoded Opus payload, or no value when rejected.
   */
  std::optional<std::vector<std::uint8_t>> test_decode_mic_packet(std::string_view client_address, std::string_view source_address, std::string_view ciphertext);

  std::vector<uint8_t> concat_and_insert(uint64_t insert_size, uint64_t slice_size, const std::string_view &data1, const std::string_view &data2);
  std::optional<std::pair<std::uint16_t, std::string_view>> parse_control_packet(const ENetPacket &packet);
  bool test_receive_ping_endpoints(bool session_id_pings);
  std::optional<std::pair<std::uint32_t, std::uint32_t>> test_accepted_peer_timeout();

  namespace fec {
    /**
     * @brief Return the production video FEC data-shard limit.
     *
     * @param percentage Recovery-shard percentage between 0 and 100.
     * @return Maximum data shards in one 8-bit Reed-Solomon block.
     */
    int max_data_shards(int percentage);
  }  // namespace fec
}  // namespace stream

/**
 * @brief Preserve the 8-bit shard limits for disabled, default, and maximum FEC.
 */
TEST(StreamFecTests, PreservesVideoShardLimits) {
  EXPECT_EQ(stream::fec::max_data_shards(0), 255);
  EXPECT_EQ(stream::fec::max_data_shards(20), 212);
  EXPECT_EQ(stream::fec::max_data_shards(100), 127);
}

/**
 * @brief Every supported FEC percentage fills the encoder without exceeding its shard limit.
 */
TEST(StreamFecTests, FitsDataAndRoundedParityWithinEncoderLimit) {
  for (int percentage = 1; percentage <= 100; ++percentage) {
    SCOPED_TRACE(percentage);
    const auto data_shards = stream::fec::max_data_shards(percentage);
    const auto parity_shards = (data_shards * percentage + 99) / 100;
    auto encoder = reed_solomon_new(data_shards, parity_shards);
    ASSERT_NE(encoder, nullptr);
    reed_solomon_release(encoder);

    const auto next_data_shards = data_shards + 1;
    const auto next_parity_shards = (next_data_shards * percentage + 99) / 100;
    EXPECT_GT(next_data_shards + next_parity_shards, RS8_DATA_SHARDS_MAX);
  }
}

TEST(StreamPingTests, KeepsLegacyAudioAndVideoSenderEndpointsSeparate) {
  for (int attempt = 0; attempt < 20; ++attempt) {
    ASSERT_TRUE(stream::test_receive_ping_endpoints(false)) << "Attempt " << attempt;
  }
}

TEST(StreamPingTests, KeepsSessionIdAudioAndVideoSenderEndpointsSeparate) {
  for (int attempt = 0; attempt < 20; ++attempt) {
    ASSERT_TRUE(stream::test_receive_ping_endpoints(true)) << "Attempt " << attempt;
  }
}

/**
 * @brief The accepted control peer's ENet retry window is extended to ping_timeout but never shortened below
 * ENet's default minimum and maximum.
 */
TEST(StreamControlTests, ConfiguresPeerTimeoutOnConnect) {
  using namespace std::chrono_literals;
  const auto original = config::stream.ping_timeout;
  auto restore = util::fail_guard([original] {
    config::stream.ping_timeout = original;
  });

  struct expected_t {
    std::chrono::milliseconds ping_timeout;
    std::uint32_t minimum;
    std::uint32_t maximum;
  };

  for (const auto &[ping_timeout, minimum, maximum] : {
         expected_t {1000ms, 5000, 30000},
         expected_t {10000ms, 10000, 30000},
         expected_t {45000ms, 45000, 45000},
       }) {
    SCOPED_TRACE(ping_timeout.count());
    config::stream.ping_timeout = ping_timeout;
    const auto timeout = stream::test_accepted_peer_timeout();
    config::stream.ping_timeout = original;
    ASSERT_TRUE(timeout.has_value());
    EXPECT_EQ(timeout->first, minimum);
    EXPECT_EQ(timeout->second, maximum);
  }
}

TEST(ConcatAndInsertTests, ConcatNoInsertionTest) {
  std::array<char, 2> b1 = {'a', 'b'};
  std::array<char, 3> b2 = {'c', 'd', 'e'};
  auto res = stream::concat_and_insert(0, 2, std::string_view {b1.data(), b1.size()}, std::string_view {b2.data(), b2.size()});
  auto expected = std::vector<uint8_t> {'a', 'b', 'c', 'd', 'e'};
  ASSERT_EQ(res, expected);
}

TEST(ConcatAndInsertTests, ConcatLargeStrideTest) {
  std::array<char, 2> b1 = {'a', 'b'};
  std::array<char, 3> b2 = {'c', 'd', 'e'};
  auto res = stream::concat_and_insert(1, b1.size() + b2.size() + 1, std::string_view {b1.data(), b1.size()}, std::string_view {b2.data(), b2.size()});
  auto expected = std::vector<uint8_t> {0, 'a', 'b', 'c', 'd', 'e'};
  ASSERT_EQ(res, expected);
}

TEST(ConcatAndInsertTests, ConcatSmallStrideTest) {
  std::array<char, 2> b1 = {'a', 'b'};
  std::array<char, 3> b2 = {'c', 'd', 'e'};
  auto res = stream::concat_and_insert(1, 1, std::string_view {b1.data(), b1.size()}, std::string_view {b2.data(), b2.size()});
  auto expected = std::vector<uint8_t> {0, 'a', 0, 'b', 0, 'c', 0, 'd', 0, 'e'};
  ASSERT_EQ(res, expected);
}

TEST(ControlPacketTests, RejectsZeroLengthPacket) {
  net::packet_t packet {enet_packet_create(nullptr, 0, 0)};

  ASSERT_NE(packet, nullptr);
  EXPECT_EQ(packet->data, nullptr);
  EXPECT_EQ(stream::parse_control_packet(*packet), std::nullopt);
}

TEST(ControlPacketTests, RejectsOneBytePacket) {
  const std::uint8_t data {0x06};
  net::packet_t packet {enet_packet_create(&data, sizeof(data), 0)};

  ASSERT_NE(packet, nullptr);
  EXPECT_EQ(stream::parse_control_packet(*packet), std::nullopt);
}

TEST(ControlPacketTests, AcceptsTypeWithoutPayload) {
  const std::array<std::uint8_t, 2> data {0x06, 0x02};
  net::packet_t packet {enet_packet_create(data.data(), data.size(), 0)};

  ASSERT_NE(packet, nullptr);
  auto message = stream::parse_control_packet(*packet);
  ASSERT_TRUE(message);
  EXPECT_EQ(message->first, 0x0206);
  EXPECT_TRUE(message->second.empty());
}

TEST(ControlPacketTests, AcceptsTypeAndPayload) {
  const std::array<std::uint8_t, 5> data {0x06, 0x02, 'a', 'b', 'c'};
  net::packet_t packet {enet_packet_create(data.data(), data.size(), 0)};

  ASSERT_NE(packet, nullptr);
  auto message = stream::parse_control_packet(*packet);
  ASSERT_TRUE(message);
  EXPECT_EQ(message->first, 0x0206);
  EXPECT_EQ(message->second, "abc");
}

/**
 * @brief Even a correctly encrypted Opus packet must come from the registered client's address.
 */
TEST(StreamMicrophoneTests, RejectsPacketsFromUnrelatedAddresses) {
  const std::string opus_silence {"\xf8\xff\xfe", 3};
  crypto::aes_t iv(16, 0);
  crypto::cipher::cbc_t cipher(crypto::aes_t(16, 0), true);
  std::vector<std::uint8_t> encrypted(32);
  const auto size = cipher.encrypt(opus_silence, encrypted.data(), &iv);
  ASSERT_GT(size, 0);
  const std::string_view payload {reinterpret_cast<const char *>(encrypted.data()), static_cast<std::size_t>(size)};
  const auto accepted = stream::test_decode_mic_packet("192.0.2.1", "192.0.2.1", payload);
  ASSERT_TRUE(accepted);
  EXPECT_EQ(std::string(accepted->begin(), accepted->end()), opus_silence);
  EXPECT_FALSE(stream::test_decode_mic_packet("192.0.2.1", "192.0.2.2", payload));
  EXPECT_FALSE(stream::test_decode_mic_packet("192.0.2.1", "2001:db8::1", payload));
  EXPECT_TRUE(stream::test_decode_mic_packet("192.0.2.1", "::ffff:192.0.2.1", payload));
  EXPECT_FALSE(stream::test_decode_mic_packet("192.0.2.1", "192.0.2.1", opus_silence));
}
