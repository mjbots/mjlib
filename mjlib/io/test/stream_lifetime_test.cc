// Copyright 2026 mjbots Robotic Systems, LLC.  info@mjbots.com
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

// Verify that a stream may be released while operations are pending,
// and that the pending handlers are still invoked exactly once.

#include "mjlib/io/stream_factory.h"

#include <chrono>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/test/auto_unit_test.hpp>

#include "mjlib/base/fail.h"

namespace base = mjlib::base;
namespace io = mjlib::io;
using tcp = boost::asio::ip::tcp;

namespace {
struct Fixture {
  boost::asio::io_context context;
  io::StreamFactory factory{context.get_executor()};
  io::SharedStream stream;
  tcp::socket peer{context};
  tcp::acceptor acceptor{context};
  char buf[64] = {};
  int read_count = 0;
  base::error_code read_ec;

  template <typename Predicate>
  void RunUntil(Predicate predicate) {
    const auto end =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!predicate() && std::chrono::steady_clock::now() < end) {
      context.restart();
      context.run_for(std::chrono::milliseconds(10));
    }
    BOOST_TEST_REQUIRE(predicate());
  }

  // Pick a port which is currently unused.
  int FindPort() {
    tcp::acceptor temp(
        context, tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0));
    return temp.local_endpoint().port();
  }

  void Create(const io::StreamFactory::Options& options) {
    factory.AsyncCreate(
        options, [&](const base::error_code& ec, io::SharedStream s) {
          base::FailIf(ec);
          stream = s;
        });
  }

  void MakeServer() {
    io::StreamFactory::Options options;
    options.type = io::StreamFactory::Type::kTcpServer;
    options.tcp_server_port = FindPort();
    Create(options);
    peer.connect(tcp::endpoint(boost::asio::ip::address_v4::loopback(),
                               options.tcp_server_port));
    RunUntil([&]() { return !!stream; });
  }

  void MakeClient() {
    const tcp::endpoint endpoint(boost::asio::ip::address_v4::loopback(), 0);
    acceptor.open(endpoint.protocol());
    acceptor.bind(endpoint);
    acceptor.listen();
    io::StreamFactory::Options options;
    options.type = io::StreamFactory::Type::kTcpClient;
    options.tcp_target = "127.0.0.1";
    options.tcp_target_port = acceptor.local_endpoint().port();
    Create(options);
    RunUntil([&]() { return !!stream; });
    acceptor.accept(peer);
  }

  void StartRead() {
    stream->async_read_some(
        boost::asio::buffer(buf),
        [&](const base::error_code& ec, std::size_t) {
          read_count++;
          read_ec = ec;
        });
  }

  void CheckAborted() {
    RunUntil([&]() { return read_count != 0; });
    // Nothing should be left outstanding.
    peer.close();
    context.restart();
    context.run_for(std::chrono::seconds(1));
    BOOST_TEST(context.stopped());
    BOOST_TEST(read_count == 1);
    BOOST_TEST((read_ec == boost::asio::error::operation_aborted));
  }
};
}

BOOST_FIXTURE_TEST_CASE(TcpClientCancelAndRelease, Fixture) {
  MakeClient();
  StartRead();
  stream->cancel();
  stream.reset();
  CheckAborted();
}

BOOST_FIXTURE_TEST_CASE(TcpClientRelease, Fixture) {
  MakeClient();
  StartRead();
  stream.reset();
  CheckAborted();
}

BOOST_FIXTURE_TEST_CASE(TcpServerCancelAndRelease, Fixture) {
  MakeServer();
  StartRead();
  stream->cancel();
  stream.reset();
  CheckAborted();
}

BOOST_FIXTURE_TEST_CASE(TcpServerRelease, Fixture) {
  MakeServer();
  StartRead();
  stream.reset();
  CheckAborted();
}

BOOST_FIXTURE_TEST_CASE(TcpServerReleaseWhileReaccepting, Fixture) {
  MakeServer();
  StartRead();
  // The server sees EOF and waits for a new connection, with the read
  // still queued.
  peer.close();
  context.restart();
  context.run_for(std::chrono::milliseconds(100));
  BOOST_TEST(read_count == 0);
  stream.reset();
  CheckAborted();
}
