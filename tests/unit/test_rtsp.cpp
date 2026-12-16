/**
 * @file tests/unit/test_rtsp.cpp
 * @brief Verify RTSP response handlers through their common dispatcher signature.
 */

// local includes
// Include before test helpers so transitive atomic includes cannot hide C++ templates inside C linkage.
#include <src/compat/moonlight.h>

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <chrono>
#include <cstdlib>
#include <format>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// lib includes
#include <boost/asio.hpp>
extern "C" {
#include <moonlight-common-c/src/Rtsp.h>
}

// local includes
#include <src/audio.h>
#include <src/config.h>
#include <src/network.h>
#include <src/process.h>
#include <src/rtsp.h>
#include <src/stream.h>
#include <src/video.h>

/**
 * @brief The Moonlight compatibility header can be included first before using the C RTSP parser.
 */
TEST(RtspHeaderTest, MoonlightCompatibilityHeaderCanPrecedeRtspParser) {
  char request[] = "OPTIONS rtsp://localhost RTSP/1.0\r\nCSeq: 42\r\n\r\n";
  RTSP_MESSAGE message {};
  ASSERT_EQ(parseRtspMessage(&message, request, sizeof(request) - 1), RTSP_ERROR_SUCCESS);
  const auto cleanup = util::fail_guard([&message]() {
    freeMessage(&message);
  });

  EXPECT_EQ(message.type, TYPE_REQUEST);
  EXPECT_EQ(message.sequenceNumber, 42);
  EXPECT_STREQ(message.message.request.command, "OPTIONS");
}

/**
 * @brief Const RTSP wire headers decode network-order lengths independently of encryption flags.
 */
TEST(RtspHeaderTest, ConstAccessorsPreserveTheSerializedHeader) {
  using rtsp_stream::encrypted_rtsp_header_t;
  for (const auto length : {0U, 1U, 0x7fffffffU}) {
    for (const bool encrypted : {false, true}) {
      const auto flags = encrypted ? encrypted_rtsp_header_t::ENCRYPTED_MESSAGE_TYPE_BIT : 0U;
      const encrypted_rtsp_header_t header {util::endian::big(length | flags), 0, {}};
      EXPECT_EQ(header.payload_length(), length);
      EXPECT_EQ(header.is_encrypted(), encrypted);
      EXPECT_EQ(header.typeAndLength, util::endian::big(length | flags));
    }
  }
}

namespace rtsp_stream {
  class rtsp_server_t;

  /**
   * @brief Release a parsed RTSP message and its allocation.
   * @param message Message to release.
   */
  void free_msg(PRTSP_MESSAGE message);

  /**
   * @brief Owning RTSP message type used by the dispatcher.
   */
  using msg_t = util::safe_ptr<RTSP_MESSAGE, &free_msg>;

  /**
   * @brief Respond to OPTIONS through the common dispatcher signature.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Request to handle.
   */
  void cmd_option(rtsp_server_t *, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);

  /**
   * @brief Respond to DESCRIBE through the common dispatcher signature.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Request to handle.
   */
  void cmd_describe(rtsp_server_t *, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);

  /**
   * @brief Validate ANNOUNCE input before creating a stream.
   *
   * @param server RTSP server, unused when validation rejects the request.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Parsed ANNOUNCE request.
   */
  void cmd_announce(rtsp_server_t *server, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);

  /**
   * @brief Respond to PLAY through the common dispatcher signature.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Request to handle.
   */
  void cmd_play(rtsp_server_t *, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);

  /**
   * @brief Respond to SETUP with the port of the requested stream.
   *
   * @param server RTSP server, unused by SETUP.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Parsed SETUP request.
   */
  void cmd_setup(rtsp_server_t *server, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);

  /**
   * @brief End a placebo app after its last stream has ended.
   *
   * @param launch_pending Whether a launch or resume is waiting for its RTSP handshake.
   */
  void clear_placebo_app(bool launch_pending);
}  // namespace rtsp_stream

namespace stream::session {
  /**
   * @brief Register a stream through the same lifecycle transition used before control publication.
   */
  void started();

  /**
   * @brief Run the lifecycle transition used after the workers have joined.
   */
  void finished();
}  // namespace stream::session

/**
 * @brief All three handlers respond with the request's sequence even without a server instance.
 */
TEST(RtspResponseTest, CommonDispatcherPreservesResponsesWithoutServerContext) {
  using boost::asio::ip::tcp;
  const std::array handlers {
    &rtsp_stream::cmd_option,
    &rtsp_stream::cmd_describe,
    &rtsp_stream::cmd_play,
  };

  for (const auto handler : handlers) {
    boost::asio::io_context io;
    tcp::acceptor acceptor {io, {boost::asio::ip::address_v4::loopback(), 0}};
    tcp::socket client {io};
    client.connect(acceptor.local_endpoint());
    auto server_socket = acceptor.accept();

    rtsp_stream::launch_session_t session {};
    rtsp_stream::msg_t request {new RTSP_MESSAGE {}};
    request->sequenceNumber = 42;
    handler(nullptr, server_socket, session, std::move(request));
    server_socket.shutdown(tcp::socket::shutdown_send);

    std::string response;
    boost::system::error_code read_error;
    boost::asio::read(client, boost::asio::dynamic_buffer(response), read_error);
    ASSERT_EQ(read_error, boost::asio::error::eof);
    EXPECT_TRUE(response.starts_with("RTSP/1.0 200 OK\r\n"));
    EXPECT_NE(response.find("CSeq: 42\r\n"), std::string::npos);

    if (handler == &rtsp_stream::cmd_describe) {
      constexpr std::string_view feature_attribute = "a=x-ss-general.featureFlags:";
      const auto feature_offset = response.find(feature_attribute);
      ASSERT_NE(feature_offset, std::string::npos);
      const auto features = std::stoul(response.substr(feature_offset + feature_attribute.size()));
      EXPECT_NE(features & platf::platform_caps::controller_model, 0U);
      EXPECT_NE(response.find("a=x-ss-general.encryptionSupported:"), std::string::npos);
      EXPECT_NE(response.find("a=fmtp:97 surround-params="), std::string::npos);
    } else {
      EXPECT_TRUE(response.ends_with("\r\n\r\n"));
    }
  }
}

/**
 * @brief Surround mappings compensate for the client swap over the channels of each layout, so every
 * speaker lands on its own position once the client applies its rotation.
 */
TEST(RtspDescribeTest, SurroundParamsCompensateClientRotationForEveryStreamConfig) {
  using boost::asio::ip::tcp;

  boost::asio::io_context io;
  tcp::acceptor acceptor {io, {boost::asio::ip::address_v4::loopback(), 0}};
  tcp::socket client {io};
  client.connect(acceptor.local_endpoint());
  auto server_socket = acceptor.accept();

  rtsp_stream::launch_session_t session {};
  rtsp_stream::msg_t request {new RTSP_MESSAGE {}};
  rtsp_stream::cmd_describe(nullptr, server_socket, session, std::move(request));
  server_socket.shutdown(tcp::socket::shutdown_send);

  std::string response;
  boost::system::error_code read_error;
  boost::asio::read(client, boost::asio::dynamic_buffer(response), read_error);
  ASSERT_EQ(read_error, boost::asio::error::eof);

  const std::string params_prefix = "a=fmtp:97 surround-params=";
  std::vector<std::string> advertised;
  for (auto start = response.find(params_prefix); start != std::string::npos;
       start = response.find(params_prefix, start + params_prefix.size())) {
    const auto end = response.find('\n', start);
    advertised.push_back(response.substr(start + params_prefix.size(), end - start - params_prefix.size()));
  }

  // moonlight-common-c moves the last speaker of a surround layout to index 3 and shifts the rest up,
  // so the compensation must cover the channels of the layout being advertised rather than a fixed range.
  const std::vector<std::pair<int, std::string>> expected {
    {audio::STEREO, "21101"},
    {audio::HIGH_STEREO, "21101"},
    {audio::SURROUND51, "642012453"},
    {audio::HIGH_SURROUND51, "660012345"},
    {audio::SURROUND71, "85301245673"},
    {audio::HIGH_SURROUND71, "88001234567"},
  };

  ASSERT_EQ(advertised.size(), expected.size());
  for (std::size_t x = 0; x < expected.size(); ++x) {
    EXPECT_EQ(advertised[x], expected[x].second) << "stream config " << expected[x].first;
  }
}

/**
 * @brief Reject invalid H.263+ resolutions before negotiating stream encryption.
 */
TEST(RtspAnnounceTest, ValidatesH263PlusDimensionsAfterApplyingResolutionCap) {
  using boost::asio::ip::tcp;

  auto &h263p = video::probed_codec_modes().h263p;
  auto &lan_encryption = config::stream.lan_encryption_mode;
  auto &max_width = config::video.max_stream_width;
  auto &max_height = config::video.max_stream_height;
  auto restore = util::fail_guard([old_h263p = h263p, old_encryption = lan_encryption, old_width = max_width, old_height = max_height] {
    video::probed_codec_modes().h263p = old_h263p;
    config::stream.lan_encryption_mode = old_encryption;
    config::video.max_stream_width = old_width;
    config::video.max_stream_height = old_height;
  });
  h263p = 2;
  // Valid resolutions reach the encryption gate without starting a stream.
  lan_encryption = config::ENCRYPTION_MODE_MANDATORY;

  /**
   * @brief One ANNOUNCE request and the expected validation response.
   */
  struct announce_case_t {
    int format;  ///< Requested video codec.
    int width;  ///< Requested width in pixels.
    int height;  ///< Requested height in pixels.
    int cap_width;  ///< Maximum width in pixels, or zero to disable capping.
    int cap_height;  ///< Maximum height in pixels, or zero to disable capping.
    int status;  ///< Expected RTSP status code.
  };

  const std::array cases {
    announce_case_t {video::format_h263p, 640, 480, 0, 0, 403},
    announce_case_t {video::format_h263p, 1366, 768, 0, 0, 400},
    announce_case_t {video::format_h263p, 640, 478, 0, 0, 400},
    announce_case_t {video::format_h263p, 0, 480, 0, 0, 400},
    announce_case_t {video::format_h263p, 640, -4, 0, 0, 400},
    announce_case_t {video::format_h263p, 1920, 1080, 1366, 800, 400},
    announce_case_t {video::format_h263p, 1920, 1080, 1280, 720, 403},
    announce_case_t {video::format_h264, 1366, 768, 0, 0, 403},
  };

  for (const auto &test_case : cases) {
    SCOPED_TRACE(std::format("{}x{} (cap {}x{}, codec {})", test_case.width, test_case.height, test_case.cap_width, test_case.cap_height, test_case.format));
    max_width = test_case.cap_width;
    max_height = test_case.cap_height;

    const auto sdp = std::format(
      "a=x-nv-audio.surround.numChannels:2\r\n"
      "a=x-nv-audio.surround.channelMask:3\r\n"
      "a=x-nv-audio.surround.AudioQuality:0\r\n"
      "a=x-nv-video[0].packetSize:1024\r\n"
      "a=x-nv-video[0].clientViewportWd:{}\r\n"
      "a=x-nv-video[0].clientViewportHt:{}\r\n"
      "a=x-nv-video[0].maxFPS:60\r\n"
      "a=x-nv-vqos[0].bw.maximumBitrateKbps:3000\r\n"
      "a=x-nv-video[0].videoEncoderSlicesPerFrame:1\r\n"
      "a=x-nv-video[0].maxNumReferenceFrames:1\r\n"
      "a=x-nv-vqos[0].bitStreamFormat:{}\r\n",
      test_case.width,
      test_case.height,
      test_case.format
    );
    auto message = std::format("ANNOUNCE rtsp://localhost RTSP/1.0\r\nCSeq: 42\r\nContent-Length: {}\r\n\r\n{}", sdp.size(), sdp);
    rtsp_stream::msg_t request {new RTSP_MESSAGE {}};
    ASSERT_EQ(parseRtspMessage(request.get(), message.data(), message.size()), RTSP_ERROR_SUCCESS);

    boost::asio::io_context io;
    tcp::acceptor acceptor {io, {boost::asio::ip::address_v4::loopback(), 0}};
    tcp::socket client {io};
    client.connect(acceptor.local_endpoint());
    auto server_socket = acceptor.accept();
    rtsp_stream::launch_session_t session {};
    rtsp_stream::cmd_announce(nullptr, server_socket, session, std::move(request));
    server_socket.shutdown(tcp::socket::shutdown_send);

    std::string response;
    boost::system::error_code read_error;
    boost::asio::read(client, boost::asio::dynamic_buffer(response), read_error);
    ASSERT_EQ(read_error, boost::asio::error::eof);
    EXPECT_TRUE(response.starts_with(std::format("RTSP/1.0 {} ", test_case.status))) << response;
  }
}

/**
 * @brief The host offers the microphone stream in DESCRIBE and SETUP only while stream_mic is enabled.
 */
TEST(RtspMicrophoneTest, OffersTheMicrophoneStreamOnlyWhileStreamMicIsEnabled) {
  using boost::asio::ip::tcp;

  auto restore = util::fail_guard([old_stream_mic = config::audio.stream_mic] {
    config::audio.stream_mic = old_stream_mic;
  });

  const auto exchange = [](auto handler, std::string message, rtsp_stream::launch_session_t &session) {
    std::string response;
    rtsp_stream::msg_t request {new RTSP_MESSAGE {}};
    if (parseRtspMessage(request.get(), message.data(), message.size()) != RTSP_ERROR_SUCCESS) {
      ADD_FAILURE() << "Couldn't parse " << message;
      return response;
    }

    boost::asio::io_context io;
    tcp::acceptor acceptor {io, {boost::asio::ip::address_v4::loopback(), 0}};
    tcp::socket client {io};
    client.connect(acceptor.local_endpoint());
    auto server_socket = acceptor.accept();
    handler(nullptr, server_socket, session, std::move(request));
    server_socket.shutdown(tcp::socket::shutdown_send);

    boost::system::error_code read_error;
    boost::asio::read(client, boost::asio::dynamic_buffer(response), read_error);
    EXPECT_EQ(read_error, boost::asio::error::eof);
    return response;
  };

  const auto mic_port = net::map_port(stream::MIC_STREAM_PORT);
  for (const bool stream_mic : {true, false}) {
    SCOPED_TRACE(stream_mic ? "stream_mic enabled" : "stream_mic disabled");
    config::audio.stream_mic = stream_mic;
    rtsp_stream::launch_session_t session {};
    session.enable_mic = !stream_mic;

    const auto description = exchange(&rtsp_stream::cmd_describe, "DESCRIBE rtsp://localhost RTSP/1.0\r\nCSeq: 6\r\n\r\n", session);
    EXPECT_TRUE(description.starts_with("RTSP/1.0 200 OK\r\n")) << description;
    EXPECT_EQ(description.find(std::format("m=audio {} RTP/AVP 96", mic_port)) != std::string::npos, stream_mic) << description;

    const auto setup = exchange(&rtsp_stream::cmd_setup, "SETUP streamid=mic/0/0 RTSP/1.0\r\nCSeq: 7\r\n\r\n", session);
    if (stream_mic) {
      EXPECT_TRUE(setup.starts_with("RTSP/1.0 200 OK\r\n")) << setup;
      EXPECT_NE(setup.find(std::format("Transport: server_port={}\r\n", mic_port)), std::string::npos) << setup;
    } else {
      EXPECT_TRUE(setup.starts_with("RTSP/1.0 404 ")) << setup;
    }
    EXPECT_EQ(session.enable_mic, stream_mic);
  }
}

/**
 * @brief Run one app through a temporary global app manager.
 */
class RtspPlaceboTest: public BaseTest {
protected:
  /**
   * @brief Set the active app manager aside.
   */
  void SetUp() override {
    BaseTest::SetUp();
    saved_proc = std::move(proc::proc);
  }

  /**
   * @brief End the test app and restore the app manager that was active before the test.
   */
  void TearDown() override {
    while (stream::session::count() > 0) {
      stream::session::finished();
    }
    rtsp_stream::test_support::expire_launch_session();
    proc::proc.terminate();
    proc::proc = std::move(saved_proc);
    BaseTest::TearDown();
  }

  /**
   * @brief Launch an app through a global app manager that knows only that app.
   *
   * @param app App to launch.
   * @return Launch status from the app manager.
   */
  static int launch(proc::ctx_t app) {
    const auto app_id = std::stoi(app.id);
    boost::process::v1::environment env = boost::this_process::environment();
    std::vector<proc::ctx_t> apps;
    apps.push_back(std::move(app));
    proc::proc = proc::proc_t {std::move(env), std::move(apps)};
    return proc::proc.execute(app_id, std::make_shared<rtsp_stream::launch_session_t>());
  }

private:
  proc::proc_t saved_proc;  ///< App manager that was active before the test.
};

/**
 * @brief The last disconnect ends a placebo app, such as Desktop, unless a launch is about to resume it.
 */
TEST_F(RtspPlaceboTest, LastDisconnectEndsPlaceboAppUnlessALaunchIsPending) {
  proc::ctx_t desktop {};
  desktop.name = "Desktop";
  desktop.id = "42";
  ASSERT_EQ(launch(std::move(desktop)), 0);
  ASSERT_EQ(proc::proc.running(), 42);

  rtsp_stream::clear_placebo_app(true);
  EXPECT_EQ(proc::proc.running(), 42);

  rtsp_stream::clear_placebo_app(false);
  EXPECT_EQ(proc::proc.running(), 0);
}

/**
 * @brief A placebo app ends when the launch that kept it running expires before any client connects.
 */
TEST_F(RtspPlaceboTest, ExpiredLaunchEndsPlaceboAppWithoutSessions) {
  proc::ctx_t desktop {};
  desktop.name = "Desktop";
  desktop.id = "42";
  ASSERT_EQ(launch(std::move(desktop)), 0);

  rtsp_stream::launch_session_raise(std::make_shared<rtsp_stream::launch_session_t>());
  EXPECT_EQ(rtsp_stream::session_count(), 0);
  EXPECT_EQ(proc::proc.running(), 42);

  rtsp_stream::test_support::expire_launch_session();
  EXPECT_EQ(proc::proc.running(), 0);
}

/**
 * @brief Joining the last stream ends Desktop immediately without waiting for RTSP housekeeping.
 */
TEST_F(RtspPlaceboTest, LastJoinedStreamEndsDesktop) {
  const auto original_revert = config::video.dd.config_revert_on_disconnect;
  const auto restore_config = util::fail_guard([original_revert]() {
    config::video.dd.config_revert_on_disconnect = original_revert;
  });
  config::video.dd.config_revert_on_disconnect = false;
  proc::ctx_t desktop {};
  desktop.name = "Desktop";
  desktop.id = "42";
  ASSERT_EQ(launch(std::move(desktop)), 0);

  stream::session::started();
  stream::session::started();
  EXPECT_EQ(stream::session::count(), 2);
  stream::session::finished();
  EXPECT_EQ(proc::proc.running(), 42);
  EXPECT_EQ(stream::session::count(), 1);
  stream::session::finished();
  EXPECT_EQ(proc::proc.running(), 0);
  EXPECT_EQ(stream::session::count(), 0);
}

/**
 * @brief A stream without an application can finish and restore its configured display state.
 */
TEST_F(RtspPlaceboTest, LastJoinedStreamWithoutAnAppLeavesHostFree) {
  proc::proc = proc::proc_t {};
  const auto original_revert = config::video.dd.config_revert_on_disconnect;
  const auto restore_config = util::fail_guard([original_revert]() {
    config::video.dd.config_revert_on_disconnect = original_revert;
  });
  config::video.dd.config_revert_on_disconnect = true;

  stream::session::started();
  stream::session::finished();
  EXPECT_EQ(proc::proc.running(), 0);
  EXPECT_EQ(stream::session::count(), 0);
}

/**
 * @brief A resume accepted before disconnect keeps Desktop until its abandoned handshake expires.
 */
TEST_F(RtspPlaceboTest, LastJoinedStreamPreservesPendingResumeUntilTimeout) {
  proc::ctx_t desktop {};
  desktop.name = "Desktop";
  desktop.id = "42";
  ASSERT_EQ(launch(std::move(desktop)), 0);

  stream::session::started();
  rtsp_stream::launch_session_raise(std::make_shared<rtsp_stream::launch_session_t>());
  stream::session::finished();
  EXPECT_EQ(proc::proc.running(), 42);
  rtsp_stream::test_support::expire_launch_session();
  EXPECT_EQ(proc::proc.running(), 0);
}

/**
 * @brief Last-stream cleanup waits for an accepted resume to publish its launch event.
 */
TEST_F(RtspPlaceboTest, LaunchAcceptanceBlocksLastJoinedStreamCleanup) {
  proc::ctx_t desktop {};
  desktop.name = "Desktop";
  desktop.id = "42";
  ASSERT_EQ(launch(std::move(desktop)), 0);
  stream::session::started();

  std::unique_lock acceptance {rtsp_stream::launch_mutex()};
  std::promise<void> started;
  auto ready = started.get_future();
  auto disconnect = std::async(std::launch::async, [&started] {
    started.set_value();
    stream::session::finished();
  });
  ready.wait();
  EXPECT_EQ(disconnect.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
  rtsp_stream::launch_session_raise(std::make_shared<rtsp_stream::launch_session_t>());
  acceptance.unlock();
  disconnect.get();

  EXPECT_EQ(stream::session::count(), 0);
  EXPECT_EQ(proc::proc.running(), 42);
  rtsp_stream::test_support::expire_launch_session();
  EXPECT_EQ(proc::proc.running(), 0);
}

/**
 * @brief Clearing an unconnected launch releases Desktop, while a mismatched clear leaves it pending.
 */
TEST_F(RtspPlaceboTest, ClearedLaunchEndsDesktopOnlyForMatchingId) {
  proc::ctx_t desktop {};
  desktop.name = "Desktop";
  desktop.id = "42";
  ASSERT_EQ(launch(std::move(desktop)), 0);

  auto pending = std::make_shared<rtsp_stream::launch_session_t>();
  pending->id = 7;
  rtsp_stream::launch_session_raise(pending);
  rtsp_stream::launch_session_clear(8);
  rtsp_stream::clear_placebo_app();
  EXPECT_EQ(proc::proc.running(), 42);
  rtsp_stream::launch_session_clear(7);
  EXPECT_EQ(proc::proc.running(), 0);
  rtsp_stream::launch_session_clear(7);
  rtsp_stream::test_support::expire_launch_session();
  EXPECT_EQ(proc::proc.running(), 0);
}

/**
 * @brief Completing or expiring a handshake preserves Desktop while a stream is registered.
 */
TEST_F(RtspPlaceboTest, LaunchClearAndTimeoutKeepAnActiveDesktopStream) {
  proc::ctx_t desktop {};
  desktop.name = "Desktop";
  desktop.id = "42";
  ASSERT_EQ(launch(std::move(desktop)), 0);

  stream::session::started();
  auto pending = std::make_shared<rtsp_stream::launch_session_t>();
  pending->id = 7;
  rtsp_stream::launch_session_raise(pending);
  rtsp_stream::launch_session_clear(7);
  EXPECT_EQ(proc::proc.running(), 42);
  rtsp_stream::launch_session_raise(pending);
  rtsp_stream::test_support::expire_launch_session();
  EXPECT_EQ(proc::proc.running(), 42);
  stream::session::finished();
  EXPECT_EQ(proc::proc.running(), 0);
}

#ifndef _WIN32
/**
 * @brief The last disconnect leaves an app whose process still runs, so its client can resume it.
 */
TEST_F(RtspPlaceboTest, LastDisconnectKeepsAnAppWhoseProcessRuns) {
  proc::ctx_t game {};
  game.name = "Game";
  game.id = "43";
  game.cmd = "sleep 30";
  ASSERT_EQ(launch(std::move(game)), 0);
  ASSERT_EQ(proc::proc.running(), 43);

  rtsp_stream::clear_placebo_app(false);
  EXPECT_EQ(proc::proc.running(), 43);

  stream::session::started();
  stream::session::finished();
  EXPECT_EQ(proc::proc.running(), 43);
  auto pending = std::make_shared<rtsp_stream::launch_session_t>();
  pending->id = 7;
  rtsp_stream::launch_session_raise(pending);
  rtsp_stream::launch_session_clear(7);
  EXPECT_EQ(proc::proc.running(), 43);
  rtsp_stream::launch_session_raise(pending);
  rtsp_stream::test_support::expire_launch_session();
  EXPECT_EQ(proc::proc.running(), 43);
}
#endif

/**
 * @brief Cleanup must wait until an accepted resume has published its pending launch.
 */
TEST_F(RtspPlaceboTest, LaunchAcceptanceBlocksExpiryCleanup) {
  proc::ctx_t desktop {};
  desktop.name = "Desktop";
  desktop.id = "42";
  ASSERT_EQ(launch(std::move(desktop)), 0);
  rtsp_stream::launch_session_raise(std::make_shared<rtsp_stream::launch_session_t>());

  std::unique_lock acceptance {rtsp_stream::launch_mutex()};
  std::promise<void> started;
  auto ready = started.get_future();
  auto expiry = std::async(std::launch::async, [&started] {
    started.set_value();
    rtsp_stream::test_support::expire_launch_session();
  });
  ready.wait();
  EXPECT_EQ(expiry.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout);
  EXPECT_EQ(proc::proc.running(), 42);
  acceptance.unlock();
  expiry.get();
  EXPECT_EQ(proc::proc.running(), 0);
}

/**
 * @brief Commandless detached applications remain resumable after disconnect and launch expiry.
 */
TEST_F(RtspPlaceboTest, KeepsCommandlessAppsWithDetachedCommands) {
  proc::ctx_t app {};
  app.name = "Detached app";
  app.id = "44";
#ifdef _WIN32
  app.detached = {"cmd /c exit 0"};
#else
  app.detached = {"true"};
#endif
  ASSERT_EQ(launch(std::move(app)), 0);
  EXPECT_FALSE(proc::proc.is_placebo());
  rtsp_stream::clear_placebo_app(false);
  EXPECT_EQ(proc::proc.running(), 44);
  stream::session::started();
  stream::session::finished();
  EXPECT_EQ(proc::proc.running(), 44);

  rtsp_stream::launch_session_raise(std::make_shared<rtsp_stream::launch_session_t>());
  rtsp_stream::test_support::expire_launch_session();
  EXPECT_EQ(proc::proc.running(), 44);
}

/**
 * @brief Auto-detached commands remain resumable after disconnect and launch expiry.
 * @details Flatpak build sandboxes cannot provide this fixture's host process launch, and Windows GitHub CI
 *          denies its interactive process launch. Desktop Windows and native POSIX builds exercise the cleanup.
 */
TEST_F(RtspPlaceboTest, KeepsCommandsThatAutoDetachAfterExiting) {
#ifdef SUNSHINE_BUILD_FLATPAK
  GTEST_SKIP() << "The auto-detach process fixture requires a host-spawn service outside the Flatpak build sandbox";
#elif defined(_WIN32)
  if (const auto *github_actions = std::getenv("GITHUB_ACTIONS"); github_actions && std::string {github_actions} == "true") {
    GTEST_SKIP() << "Windows GitHub CI denies interactive process launches, as covered by the external-command tests";
  }
#endif
  proc::ctx_t app {};
  app.name = "Auto-detached app";
  app.id = "45";
  app.auto_detach = true;
#ifdef _WIN32
  app.cmd = "cmd /c exit 0";
#else
  app.cmd = "true";
#endif
  ASSERT_EQ(launch(std::move(app)), 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  ASSERT_EQ(proc::proc.running(), 45);
  EXPECT_FALSE(proc::proc.is_placebo());
  rtsp_stream::clear_placebo_app(false);
  EXPECT_EQ(proc::proc.running(), 45);
  stream::session::started();
  stream::session::finished();
  EXPECT_EQ(proc::proc.running(), 45);

  rtsp_stream::launch_session_raise(std::make_shared<rtsp_stream::launch_session_t>());
  rtsp_stream::test_support::expire_launch_session();
  EXPECT_EQ(proc::proc.running(), 45);
}
