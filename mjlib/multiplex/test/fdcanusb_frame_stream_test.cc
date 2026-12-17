// Copyright 2023 mjbots Robotic Systems, LLC.  info@mjbots.com
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "mjlib/multiplex/fdcanusb_frame_stream.h"

#include <chrono>
#include <optional>
#include <thread>

#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/write.hpp>
#include <boost/test/auto_unit_test.hpp>

#include "mjlib/io/stream_pipe_factory.h"
#include "mjlib/io/test/reader.h"

namespace io = mjlib::io;
using mjlib::multiplex::Frame;
using mjlib::multiplex::FdcanusbFrameStream;

namespace {
struct Fixture {
  void Poll() {
    context.poll();
    context.restart();
  }

  boost::asio::io_context context;
  io::StreamPipeFactory pipe_factory{context.get_executor()};
  io::SharedStream client_side{pipe_factory.GetStream("", 1)};
  FdcanusbFrameStream dut{context.get_executor(), {}, client_side.get()};

  io::SharedStream server_side{pipe_factory.GetStream("", 0)};
  io::test::Reader server_reader{server_side.get()};
};
}

BOOST_FIXTURE_TEST_CASE(FdcanusbFrameStreamWriteTest, Fixture) {
  Frame to_send;
  to_send.source_id = 1;
  to_send.dest_id = 2;
  to_send.request_reply = false;
  to_send.payload = "a";

  int write_done = 0;
  dut.AsyncWrite(&to_send, [&](const mjlib::base::error_code& ec) {
      mjlib::base::FailIf(ec);
      write_done++;
    });

  BOOST_TEST(write_done == 0);
  BOOST_TEST(server_reader.data().empty());

  Poll();

  BOOST_TEST(write_done == 1);
  BOOST_TEST(server_reader.data() ==
             "can send 102 61\n");
}

BOOST_FIXTURE_TEST_CASE(WriteDlcRoundupTest, Fixture) {
  Frame to_send;
  to_send.source_id = 1;
  to_send.dest_id = 2;
  to_send.request_reply = true;
  to_send.payload = "abcdefghi";

  int write_done = 0;
  dut.AsyncWrite(&to_send, [&](const mjlib::base::error_code& ec) {
      mjlib::base::FailIf(ec);
      write_done++;
    });

  Poll();

  BOOST_TEST(write_done == 1);
  BOOST_TEST(server_reader.data() ==
             "can send 8102 616263646566676869505050\n");
}

BOOST_FIXTURE_TEST_CASE(FdcanusbFrameStreamReadTest, Fixture) {
  Frame to_receive;
  int read_done = 0;

  dut.AsyncRead(&to_receive, {}, [&](auto&& ec) {
      mjlib::base::FailIf(ec);
      read_done++;
    });

  BOOST_TEST(read_done == 0);
  Poll();
  BOOST_TEST(read_done == 0);

  int write_done = 0;
  boost::asio::async_write(
      *server_side,
      boost::asio::buffer("\n\nrcv 405 20\n", 13),
      [&](auto&& ec, size_t size) {
        mjlib::base::FailIf(ec);
        write_done++;
        BOOST_TEST(size == 13);
      });

  BOOST_TEST(write_done == 0);

  Poll();

  BOOST_TEST(read_done == 1);
  BOOST_TEST(write_done == 1);

  BOOST_TEST(to_receive.source_id == 4);
  BOOST_TEST(to_receive.dest_id == 5);
  BOOST_TEST(to_receive.payload == " ");
}

BOOST_FIXTURE_TEST_CASE(FdcanusbStaleReadTest, Fixture) {
  // Make sure we keep reporting that data is available if we happen
  // to get a read from a previous poll that timed out.

  BOOST_TEST(!dut.read_data_queued());

  Frame poll_frame;
  poll_frame.source_id = 1;
  poll_frame.dest_id = 2;
  poll_frame.request_reply = true;
  poll_frame.payload = "";

  int write_done = 0;
  dut.AsyncWrite(&poll_frame, [&](const mjlib::base::error_code& ec) {
      mjlib::base::FailIf(ec);
      write_done++;
    });

  BOOST_TEST(write_done == 0);
  BOOST_TEST(server_reader.data().empty());

  Poll();

  BOOST_TEST(write_done == 1);
  BOOST_TEST(server_reader.data() == "can send 8102 \n");
  server_reader.clear();

  // Start reading.
  Frame to_receive;
  int read_done = 0;
  dut.AsyncRead(&to_receive, {}, [&](auto&& ec) {
      mjlib::base::FailIf(ec);
      read_done++;
    });

  Poll();

  BOOST_TEST(read_done == 0);
  BOOST_TEST(dut.read_data_queued());

  // Send a received CAN frame before the OK response from our poll.
  boost::asio::async_write(
      *server_side,
      boost::asio::buffer("rcv 201 20\r\n", 12),
      [&](auto&& ec, size_t) {
        mjlib::base::FailIf(ec);
      });

  Poll();

  BOOST_TEST(read_done == 1);
  // We haven't seen all our OKs yet, so we believe more to be
  // outstanding.
  BOOST_TEST(dut.read_data_queued());

  // Read again.
  dut.AsyncRead(&to_receive, {}, [&](auto&& ec) {
      mjlib::base::FailIf(ec);
      read_done++;
    });

  Poll();

  BOOST_TEST(read_done == 1);

  // Now send our OK, followed by another CAN frame.
  boost::asio::async_write(
      *server_side,
      boost::asio::buffer("OK\r\nrcv 201 20\r\n", 16),
      [&](auto&& ec, size_t) {
        mjlib::base::FailIf(ec);
      });

  Poll();

  BOOST_TEST(read_done == 2);
  BOOST_TEST(!dut.read_data_queued());
}

BOOST_FIXTURE_TEST_CASE(FdcanusbBackToBackFramesTest, Fixture) {
  // Two rcv frames arrive in a single OS read.  The first AsyncRead
  // consumes the first; the second AsyncRead must consume the
  // already-buffered second frame without needing any further bytes
  // from the device.
  Frame to_receive1;
  int read_done = 0;
  dut.AsyncRead(&to_receive1, {}, [&](auto&& ec) {
      mjlib::base::FailIf(ec);
      read_done++;
    });

  int write_done = 0;
  boost::asio::async_write(
      *server_side,
      boost::asio::buffer("rcv 201 20\r\nrcv 405 30\r\n", 24),
      [&](auto&& ec, size_t) {
        mjlib::base::FailIf(ec);
        write_done++;
      });

  Poll();

  BOOST_TEST(write_done == 1);
  BOOST_TEST(read_done == 1);
  BOOST_TEST(to_receive1.source_id == 2);
  BOOST_TEST(to_receive1.dest_id == 1);

  // Second AsyncRead with no further server bytes.
  Frame to_receive2;
  dut.AsyncRead(&to_receive2, {}, [&](auto&& ec) {
      mjlib::base::FailIf(ec);
      read_done++;
    });

  Poll();

  BOOST_TEST(read_done == 2);
  BOOST_TEST(to_receive2.source_id == 4);
  BOOST_TEST(to_receive2.dest_id == 5);
}

namespace {
/// Allows the frame stream to be destroyed while the underlying stream
/// lives on.
struct DestroyFixture {
  DestroyFixture() {
    dut.emplace(context.get_executor(), FdcanusbFrameStream::Options(),
                client_side.get());
  }

  void Poll() {
    context.poll();
    context.restart();
  }

  void StartRead(boost::posix_time::time_duration timeout) {
    dut->AsyncRead(&to_receive, timeout, [&](auto&&) {
        read_done++;
      });
    Poll();
    BOOST_TEST(read_done == 0);
  }

  // Complete the read which is still pending on the underlying stream.
  void WriteFromServer() {
    int write_done = 0;
    boost::asio::async_write(
        *server_side,
        boost::asio::buffer("rcv 405 20\n", 11),
        [&](auto&& ec, size_t) {
          mjlib::base::FailIf(ec);
          write_done++;
        });
    Poll();
    BOOST_TEST(write_done == 1);
  }

  boost::asio::io_context context;
  io::StreamPipeFactory pipe_factory{context.get_executor()};
  io::SharedStream client_side{pipe_factory.GetStream("", 1)};
  io::SharedStream server_side{pipe_factory.GetStream("", 0)};
  std::optional<FdcanusbFrameStream> dut;

  Frame to_receive;
  int read_done = 0;
};
}

BOOST_FIXTURE_TEST_CASE(FdcanusbFrameStreamDestroyDuringRead, DestroyFixture) {
  StartRead({});
  dut.reset();
  WriteFromServer();

  // The callback is discarded.
  BOOST_TEST(read_done == 0);
}

BOOST_FIXTURE_TEST_CASE(FdcanusbFrameStreamDestroyAbortedRead, DestroyFixture) {
  StartRead({});
  dut.reset();
  client_side->cancel();
  Poll();
  BOOST_TEST(read_done == 0);
}

BOOST_FIXTURE_TEST_CASE(FdcanusbFrameStreamDestroyExpiredTimer, DestroyFixture) {
  StartRead(boost::posix_time::milliseconds(5));

  // Queue something ahead of the expired timer's handler, which
  // destroys the stream when that handler is already ready to run.
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  boost::asio::post(context, [&]() { dut.reset(); });
  Poll();
  BOOST_TEST(read_done == 0);
}

BOOST_FIXTURE_TEST_CASE(FdcanusbFrameStreamDestroyDuringWrite, DestroyFixture) {
  Frame to_send;
  to_send.source_id = 1;
  to_send.dest_id = 2;
  to_send.request_reply = false;
  to_send.payload = "a";

  int write_done = 0;
  dut->AsyncWrite(&to_send, [&](const mjlib::base::error_code& ec) {
      mjlib::base::FailIf(ec);
      write_done++;
    });
  Poll();
  BOOST_TEST(write_done == 0);

  dut.reset();

  // The data must still be valid when the peer gets around to reading.
  io::test::Reader server_reader{server_side.get()};
  Poll();
  BOOST_TEST(write_done == 1);
  BOOST_TEST(server_reader.data() == "can send 102 61\n");
}
