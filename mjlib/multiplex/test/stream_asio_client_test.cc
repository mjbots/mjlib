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

#include "mjlib/multiplex/stream_asio_client.h"

#include <optional>

#include <boost/asio/io_context.hpp>
#include <boost/asio/write.hpp>
#include <boost/test/auto_unit_test.hpp>

#include "mjlib/io/debug_deadline_service.h"
#include "mjlib/io/stream_pipe_factory.h"
#include "mjlib/io/test/reader.h"

#include "mjlib/multiplex/rs485_frame_stream.h"

namespace base = mjlib::base;
namespace io = mjlib::io;
namespace mp = mjlib::multiplex;
using mp::StreamAsioClient;

namespace {
struct Fixture {
  void Poll() {
    context.poll();
    context.restart();
  }

  void PollOne() {
    context.poll_one();
    context.restart();
  }

  void AsyncRegister(const mp::RegisterRequest& request_in) {
    request = {{2, request_in}};
    reply = {};

    dut.AsyncTransmit(
        &request,
        &reply,
        [this](const base::error_code& ec) {
          mjlib::base::FailIf(ec);
          this->register_done++;
        });
  }

  boost::asio::io_context context;
  boost::asio::any_io_executor executor{context.get_executor()};
  io::DebugDeadlineService* const debug_service{
    io::DebugDeadlineService::Install(context)};
  io::StreamPipeFactory pipe_factory{executor};
  io::SharedStream client_side{pipe_factory.GetStream("", 1)};
  mp::Rs485FrameStream frame_stream{context.get_executor(), {}, client_side.get()};
  StreamAsioClient dut{&frame_stream};

  io::SharedStream server_side{pipe_factory.GetStream("", 0)};
  io::test::Reader server_reader{server_side.get()};

  int register_done = 0;

  mp::AsioClient::Request request;
  mp::AsioClient::Reply reply;
};
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientRegisterNoReply, Fixture) {
  mp::RegisterRequest request;
  request.WriteSingle(1, static_cast<int8_t>(10));

  AsyncRegister(request);

  BOOST_TEST(register_done == 0);

  Poll();

  BOOST_TEST(register_done == 1);
  BOOST_TEST(reply.size() == 0);
  BOOST_TEST(server_reader.data().size() == 10u);
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientRegisterReply, Fixture) {
  mp::RegisterRequest request;
  request.ReadSingle(3, 0);

  AsyncRegister(request);

  BOOST_TEST(register_done == 0);
  Poll();

  BOOST_TEST(register_done == 0);
  BOOST_TEST(server_reader.data().size() == 9u);

  // Write the device's reply.
  int write_done = 0;
  boost::asio::async_write(
      *server_side,
      boost::asio::buffer("\x54\xab\x02\x00\x03\x21\x03\x04\xaa\xcf", 10),
      [&](auto&& ec, size_t) {
        base::FailIf(ec);
        write_done++;
      });

  BOOST_TEST(write_done == 0);

  Poll();
  BOOST_TEST(write_done == 1);
  BOOST_TEST(register_done == 1);
  BOOST_TEST(reply.size() == 1);
  const auto it = std::find_if(reply.begin(), reply.end(),
                               [](const auto& v) { return v.reg == 3; });
  BOOST_TEST((it != reply.end()));
  BOOST_TEST((it->value == mp::Format::ReadResult(
                  mp::Format::Value(static_cast<int8_t>(4)))));
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientTunnelWrite, Fixture) {
  auto tunnel = dut.MakeTunnel(2, 3);

  int write_done = 0;
  size_t size = 0;
  tunnel->async_write_some(
      boost::asio::buffer("hello", 5),
      [&](auto&& ec, size_t size_in) {
        base::FailIf(ec);
        write_done++;
        size = size_in;
      });

  BOOST_TEST(write_done == 0);
  Poll();
  BOOST_TEST(write_done == 1);
  BOOST_TEST(size == 5u);
  BOOST_TEST(server_reader.data().size() == 15u);
  BOOST_TEST(server_reader.data() ==
             std::string("\x54\xab\x00\x02\x08\x40\x03\x05hello\xb7\xe2", 15));
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientTunnelRead, Fixture) {
  auto tunnel = dut.MakeTunnel(2, 3);

  char buf[10] = {};
  int read_done = 0;
  size_t size = 0;
  tunnel->async_read_some(
      boost::asio::buffer(buf),
      [&](auto&&ec, size_t size_in) {
        base::FailIf(ec);
        read_done++;
        size = size_in;
      });

  BOOST_TEST(read_done == 0);

  Poll();

  BOOST_TEST(read_done == 0);
  BOOST_TEST(server_reader.data() ==
             std::string("\x54\xab\x80\x02\x03\x40\x03\x00\x96\x38", 10));

  // Now respond with some data.
  boost::asio::async_write(
      *server_side,
      boost::asio::buffer("\x54\xab\x02\x00\x05\x41\x03\x02\x61\x62\xa8\x40", 12),
      [&](auto&& ec, size_t) {
        base::FailIf(ec);
      });

  Poll();

  BOOST_TEST(read_done == 1);
  BOOST_TEST(size == 2);
  BOOST_TEST(std::string(buf, 2) == "ab");
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientTunnelReadOverflow, Fixture) {
  // Same on-the-wire response as StreamAsioClientTunnelRead (2 bytes
  // "ab"), but the user's buffer is only 1 byte.  Pre-fix the size
  // reported to the handler was the frame's claimed size (2), even
  // though only 1 byte was actually copied into the buffer.
  auto tunnel = dut.MakeTunnel(2, 3);

  char buf[1] = {};
  int read_done = 0;
  size_t size = 0;
  tunnel->async_read_some(
      boost::asio::buffer(buf),
      [&](auto&& ec, size_t size_in) {
        base::FailIf(ec);
        read_done++;
        size = size_in;
      });

  Poll();

  boost::asio::async_write(
      *server_side,
      boost::asio::buffer("\x54\xab\x02\x00\x05\x41\x03\x02\x61\x62\xa8\x40", 12),
      [&](auto&& ec, size_t) {
        base::FailIf(ec);
      });

  Poll();

  BOOST_TEST(read_done == 1);
  BOOST_TEST(size <= 1u);
  BOOST_TEST(buf[0] == 'a');
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientTunnelWriteCancel, Fixture) {
  // Cancelling a tunnel after async_write_some has been queued used
  // to leave write_handler_ empty, after which the cancel-stub
  // invoked an empty fu2::unique_function and threw
  // bad_function_call.
  auto tunnel = dut.MakeTunnel(2, 3);

  int write_done = 0;
  base::error_code last_ec;
  tunnel->async_write_some(
      boost::asio::buffer("hello", 5),
      [&](auto&& ec, size_t) { write_done++; last_ec = ec; });

  BOOST_TEST(write_done == 0);
  tunnel->cancel();
  Poll();

  BOOST_TEST(write_done == 1);
  BOOST_TEST(last_ec == boost::asio::error::operation_aborted);
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientTunnelReadCancel, Fixture) {
  auto tunnel = dut.MakeTunnel(2, 3);

  char buf[10] = {};
  int read_done = 0;
  size_t size = 0;
  tunnel->async_read_some(
      boost::asio::buffer(buf),
      [&](auto&&ec, size_t size_in) {
        BOOST_TEST(!!ec);
        read_done++;
        size = size_in;
      });

  BOOST_TEST(read_done == 0);

  Poll();

  BOOST_TEST(read_done == 0);
  BOOST_TEST(server_reader.data() ==
             std::string("\x54\xab\x80\x02\x03\x40\x03\x00\x96\x38", 10));

  tunnel->cancel();
  debug_service->SetTime(
      debug_service->now() + boost::posix_time::milliseconds(100));

  Poll();

  BOOST_TEST(read_done == 1);

  // Now respond with some data.
  boost::asio::async_write(
      *server_side,
      boost::asio::buffer("\x54\xab\x02\x00\x05\x41\x03\x02\x61\x62\xa8\x40", 12),
      [&](auto&& ec, size_t) {
        base::FailIf(ec);
      });

  Poll();

  BOOST_TEST(read_done == 1);
  BOOST_TEST(buf[0] == 0);
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientTunnelReadCancelRace, Fixture) {
  auto tunnel = dut.MakeTunnel(2, 3);

  char buf[10] = {};
  int read_done = 0;
  size_t size = 0;
  tunnel->async_read_some(
      boost::asio::buffer(buf),
      [&](auto&&ec, size_t size_in) {
        BOOST_TEST(!!ec);
        read_done++;
        size = size_in;
      });

  BOOST_TEST(read_done == 0);

  // Poll until just when data appears... this means that not all
  // callbacks will have been invoked internally.
  while (server_reader.data().size() != 10) {
    PollOne();
  }

  tunnel->cancel();

  // We should be good and canceled, so should be safe to read again.
  char buf2[10] = {};
  int read_done2 = 0;
  tunnel->async_read_some(
      boost::asio::buffer(buf2),
      [&](auto&& ec, size_t) {
        BOOST_TEST(!!ec);
        read_done2++;
      });

  // Now respond with some data.
  boost::asio::async_write(
      *server_side,
      boost::asio::buffer("\x54\xab\x02\x00\x05\x41\x03\x02\x61\x62\xa8\x40", 12),
      [&](auto&& ec, size_t) {
        base::FailIf(ec);
      });

  Poll();

  // It is undefined whether the new data gets into the new buffer or
  // not.  But what definitely *shouldn't* happen is for the new data
  // to get into the old buffer, since we canceled the read before the
  // data was there.
  BOOST_TEST(read_done == 1);
  BOOST_TEST(buf[0] == 0);

  BOOST_TEST(((read_done2 == 0) || (read_done2 == 1)));
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientTunnelReadFlush, Fixture) {
  auto tunnel = dut.MakeTunnel(2, 3);

  // Assume the device had some timing issues and sent a bunch of
  // replies all at once.
  char buf[10] = {};
  int read_done = 0;
  size_t size = 0;
  tunnel->async_read_some(
      boost::asio::buffer(buf),
      [&](auto&&ec, size_t size_in) {
        base::FailIf(ec);
        read_done++;
        size = size_in;
      });

  BOOST_TEST(read_done == 0);

  Poll();

  BOOST_TEST(read_done == 0);
  BOOST_TEST(server_reader.data() ==
             std::string("\x54\xab\x80\x02\x03\x40\x03\x00\x96\x38", 10));

  // Now respond with some data.
  boost::asio::async_write(
      *server_side,
      boost::asio::buffer(
          "\x54\xab\x02\x00\x04\x41\x03\x01\x63\x95\x1f"
          "\x54\xab\x02\x00\x03\x41\x03\x00\x45\x14"
          "\x54\xab\x02\x00\x05\x41\x03\x02\x61\x62\xa8\x40"
          "\x54\xab\x02\x00\x03\x41\x03\x00\x45\x14",
          43),
      [&](auto&& ec, size_t) {
        base::FailIf(ec);
      });

  Poll();

  BOOST_TEST(read_done == 1);
  BOOST_TEST(size == 3);
  BOOST_TEST(std::string(buf, 3) == "cab");

  // And it shouldn't have emitted any more polls.
  BOOST_TEST(server_reader.data() ==
             std::string("\x54\xab\x80\x02\x03\x40\x03\x00\x96\x38", 10));
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientTunnelReadFlushRace, Fixture) {
  // Here, if there were multiple tunnels outstanding, and a bunch of
  // data came in at once that needed a flush, we could assert because
  // the tunnel was calling read outside of the ExclusiveCommand lock.

  auto tunnel = dut.MakeTunnel(2, 3);
  auto tunnel2 = dut.MakeTunnel(2, 4);

  // Assume the device had some timing issues and sent a bunch of
  // replies all at once.
  char buf[10] = {};
  int read_done = 0;
  size_t size = 0;
  tunnel->async_read_some(
      boost::asio::buffer(buf),
      [&](auto&&ec, size_t size_in) {
        base::FailIf(ec);
        read_done++;
        size = size_in;
      });

  BOOST_TEST(read_done == 0);

  // Kick off the second one as well so that it gets in the queue.
  char buf2[10] = {};
  int read2_done = 0;
  size_t size2 = 0;
  tunnel2->async_read_some(
      boost::asio::buffer(buf2),
      [&](auto&&ec, size_t size_in) {
        base::FailIf(ec);
        read2_done++;
        size2 = size_in;
      });

  BOOST_TEST(read2_done == 0);

  Poll();

  BOOST_TEST(read_done == 0);
  BOOST_TEST(server_reader.data() ==
             std::string("\x54\xab\x80\x02\x03\x40\x03\x00\x96\x38", 10));

  // Now respond with some data.
  boost::asio::async_write(
      *server_side,
      boost::asio::buffer(
          "\x54\xab\x02\x00\x04\x41\x03\x01\x63\x95\x1f"
          "\x54\xab\x02\x00\x04\x41\x03\x01\x64\x72\x6f"
          "\x54\xab\x02\x00\x05\x41\x03\x02\x61\x62\xa8\x40"
          "\x54\xab\x02\x00\x05\x41\x03\x02\x65\x66\xe8\xcc"
          "\x54\xab\x02\x00\x05\x41\x03\x02\x67\x68\x44\x4b"
          "\x54\xab\x02\x00\x05\x41\x03\x02\x69\x6a\x09\x48",
          70),
      [&](auto&& ec, size_t) {
        base::FailIf(ec);
      });

  Poll();

  BOOST_TEST(read_done == 1);
  BOOST_TEST(size == 10);
  BOOST_TEST(std::string(buf, 10) == "cdabefghij");

  // And now the second tunnel should have had a chance to send out a
  // poll.
  BOOST_TEST(server_reader.data() ==
             std::string("\x54\xab\x80\x02\x03\x40\x03\x00\x96\x38"
                         "\x54\xab\x80\x02\x03\x40\x04\x00\x01\xa1",
                         20));
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientTunnelReadCancelBeforeStart, Fixture) {
  // Canceling a read whose command had been dispatched, but not yet
  // run, used to leave the client locked forever.
  auto tunnel = dut.MakeTunnel(2, 3);

  char buf[10] = {};
  int read_done = 0;
  tunnel->async_read_some(
      boost::asio::buffer(buf),
      [&](auto&& ec, size_t) {
        BOOST_TEST((ec == boost::asio::error::operation_aborted));
        read_done++;
      });
  tunnel->cancel();
  Poll();
  BOOST_TEST(read_done == 1);
  BOOST_TEST(server_reader.data().empty());

  mp::RegisterRequest to_send;
  to_send.WriteSingle(1, static_cast<int8_t>(10));
  AsyncRegister(to_send);
  Poll();
  BOOST_TEST(register_done == 1);
}

namespace {
/// Allows the client to be destroyed before anything else.
struct DestroyFixture {
  struct Result {
    int count = 0;
    base::error_code ec;

    bool aborted() const {
      return count == 1 && ec == boost::asio::error::operation_aborted;
    }
  };

  DestroyFixture() {
    frame_stream.emplace(
        executor, mp::Rs485FrameStream::Options(), client_side.get());
    dut.emplace(&*frame_stream);

    mp::RegisterRequest read;
    read.ReadSingle(3, 0);
    // Have more than one, to exercise sequencing.
    read_request = {{2, read}, {2, read}};

    mp::RegisterRequest write;
    write.WriteSingle(1, static_cast<int8_t>(10));
    write_request = {{2, write}, {3, write}};
  }

  void Poll() {
    context.poll();
    context.restart();
  }

  void Transmit(const mp::AsioClient::Request* request, Result* result) {
    dut->AsyncTransmit(
        request, &reply, [result](const base::error_code& ec) {
          result->count++;
          result->ec = ec;
        });
  }

  void Read(io::AsyncStream* tunnel, Result* result) {
    tunnel->async_read_some(
        boost::asio::buffer(buf),
        [result](const base::error_code& ec, size_t) {
          result->count++;
          result->ec = ec;
        });
  }

  void Write(io::AsyncStream* tunnel, Result* result) {
    tunnel->async_write_some(
        boost::asio::buffer("hello", 5),
        [result](const base::error_code& ec, size_t) {
          result->count++;
          result->ec = ec;
        });
  }

  void WriteFromServer(const std::string& data) {
    boost::asio::async_write(
        *server_side, boost::asio::buffer(data),
        [&](auto&& ec, size_t) { base::FailIf(ec); });
    Poll();
  }

  void AdvanceTime() {
    debug_service->SetTime(
        debug_service->now() + boost::posix_time::milliseconds(100));
    Poll();
  }

  const std::string kRegisterReply{
    "\x54\xab\x02\x00\x03\x21\x03\x04\xaa\xcf", 10};
  const std::string kTunnelReply{
    "\x54\xab\x02\x00\x05\x41\x03\x02\x61\x62\xa8\x40", 12};

  boost::asio::io_context context;
  boost::asio::any_io_executor executor{context.get_executor()};
  io::DebugDeadlineService* const debug_service{
    io::DebugDeadlineService::Install(context)};
  io::StreamPipeFactory pipe_factory{executor};
  io::SharedStream client_side{pipe_factory.GetStream("", 1)};
  io::SharedStream server_side{pipe_factory.GetStream("", 0)};
  io::test::Reader server_reader{server_side.get()};
  std::optional<mp::Rs485FrameStream> frame_stream;
  std::optional<StreamAsioClient> dut;

  mp::AsioClient::Request read_request;
  mp::AsioClient::Request write_request;
  mp::AsioClient::Reply reply;

  // Exactly the size of the data in kTunnelReply, so that tunnel reads
  // do not try to flush any subsequent frames.
  char buf[2] = {};
};
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientDestroyBeforeStart, DestroyFixture) {
  Result read, write;
  Transmit(&read_request, &read);
  Transmit(&write_request, &write);
  dut.reset();
  Poll();
  BOOST_TEST(read.aborted());
  BOOST_TEST(write.aborted());
  BOOST_TEST(server_reader.data().empty());
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientDestroyDuringReply, DestroyFixture) {
  Result active, queued;
  Transmit(&read_request, &active);
  Transmit(&write_request, &queued);
  Poll();
  BOOST_TEST(active.count == 0);
  BOOST_TEST(queued.count == 0);

  dut.reset();
  Poll();
  BOOST_TEST(active.aborted());
  BOOST_TEST(queued.aborted());

  // The frame stream still has a read outstanding.
  WriteFromServer(kRegisterReply);
  AdvanceTime();
  BOOST_TEST(active.count == 1);
  BOOST_TEST(queued.count == 1);
  BOOST_TEST(reply.empty());
}

BOOST_AUTO_TEST_CASE(StreamAsioClientDestroyEachStep) {
  // Destroy after every possible number of handlers have run, both
  // with and without the frame stream going away too.
  for (int steps = 0; steps < 60; steps++) {
    for (const bool destroy_frame_stream : {false, true}) {
      DestroyFixture f;
      DestroyFixture::Result read, write, tunnel_read, tunnel_write;
      f.Transmit(&f.write_request, &write);
      f.Transmit(&f.read_request, &read);
      auto tunnel = f.dut->MakeTunnel(2, 3);
      f.Read(tunnel.get(), &tunnel_read);
      f.Write(tunnel.get(), &tunnel_write);

      // The second register read is queued after the tunnel operations.
      const std::string replies =
          f.kRegisterReply + f.kTunnelReply + f.kRegisterReply;
      boost::asio::async_write(
          *f.server_side, boost::asio::buffer(replies),
          [&](auto&& ec, size_t) { base::FailIf(ec); });

      for (int i = 0; i < steps; i++) {
        f.context.poll_one();
        f.context.restart();
      }

      f.dut.reset();
      if (destroy_frame_stream) { f.frame_stream.reset(); }
      f.Poll();
      f.AdvanceTime();

      BOOST_TEST(read.count == 1);
      BOOST_TEST(write.count == 1);
      BOOST_TEST(tunnel_read.count == 1);
      BOOST_TEST(tunnel_write.count == 1);

      // Make sure that we covered everything up to completion.
      if (steps == 0) { BOOST_TEST(write.aborted()); }
      if (steps == 59) {
        BOOST_TEST(!write.ec);
        BOOST_TEST(!read.ec);
        BOOST_TEST(!tunnel_read.ec);
        BOOST_TEST(!tunnel_write.ec);
      }
    }
  }
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientDestroyInCallback, DestroyFixture) {
  int done = 0;
  dut->AsyncTransmit(
      &write_request, nullptr, [&](const base::error_code& ec) {
        base::FailIf(ec);
        done++;
        dut.reset();
      });
  Poll();
  BOOST_TEST(done == 1);
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientDestroyWithTunnel, DestroyFixture) {
  auto active = dut->MakeTunnel(2, 3);
  auto queued = dut->MakeTunnel(2, 4);
  Result active_read, queued_read, queued_write;
  Read(active.get(), &active_read);
  Read(queued.get(), &queued_read);
  Write(queued.get(), &queued_write);
  Poll();
  BOOST_TEST(active_read.count == 0);

  dut.reset();
  Poll();
  BOOST_TEST(active_read.aborted());
  BOOST_TEST(queued_read.aborted());
  BOOST_TEST(queued_write.aborted());

  WriteFromServer(kTunnelReply);
  AdvanceTime();
  BOOST_TEST(active_read.count == 1);
  BOOST_TEST(buf[0] == 0);

  // The tunnel can still be used, although everything fails.
  Result late_read, late_write;
  Read(active.get(), &late_read);
  Write(active.get(), &late_write);
  active->cancel();
  Poll();
  BOOST_TEST(late_read.aborted());
  BOOST_TEST(late_write.aborted());
}

BOOST_FIXTURE_TEST_CASE(StreamAsioClientDestroyDuringPollWait, DestroyFixture) {
  auto tunnel = dut->MakeTunnel(2, 3);
  Result read;
  Read(tunnel.get(), &read);
  Poll();
  // Time out the response, which leaves us waiting to poll again.
  AdvanceTime();
  BOOST_TEST(read.count == 0);

  dut.reset();
  Poll();
  AdvanceTime();
  BOOST_TEST(read.aborted());
}
