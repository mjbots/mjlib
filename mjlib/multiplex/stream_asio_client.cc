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

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <boost/asio/post.hpp>
#include <boost/asio/write.hpp>
#include <boost/crc.hpp>

#include "mjlib/base/fail.h"
#include "mjlib/base/fast_stream.h"
#include "mjlib/io/deadline_timer.h"
#include "mjlib/io/exclusive_command.h"
#include "mjlib/io/offset_buffer.h"

#include "mjlib/multiplex/frame_stream.h"
#include "mjlib/multiplex/stream.h"

namespace pl = std::placeholders;

namespace mjlib {
namespace multiplex {
namespace {
const boost::posix_time::time_duration kDefaultTimeout =
    boost::posix_time::milliseconds(15);

template <typename T>
uint32_t u32(T value) {
  return static_cast<uint32_t>(value);
}

// For both of these, when canceled is set, the handler has already
// been invoked and the buffers may no longer be valid.
struct ReadContext {
  io::ReadHandler handler;
  io::MutableBufferSequence buffers;
  bool canceled = false;
  size_t bytes_read = 0;
};

struct WriteContext {
  io::WriteHandler handler;
  io::ConstBufferSequence buffers;
  bool canceled = false;
};
}

// The frame stream can hold on to our handlers and frames after the
// client has been destroyed.  Thus anything given to it shares
// ownership of this class.  When the client is destroyed, Close()
// aborts everything outstanding, after which any handlers that do get
// invoked must do nothing.  In particular, the frame stream itself may
// no longer exist.
//
// Commands given to 'lock_' can safely use a raw 'this', because they
// and their handlers are never invoked after it is destroyed.
class StreamAsioClient::Impl
    : public std::enable_shared_from_this<StreamAsioClient::Impl> {
 public:
  Impl(FrameStream* frame_stream, const Options& options)
      : options_(options),
        frame_stream_(*frame_stream) {
    lock_.emplace(executor_);
  }

  void Close() {
    closed_ = true;

    const auto transactions = std::move(transactions_);
    transactions_.clear();
    for (auto& transaction : transactions) {
      boost::asio::post(
          executor_,
          std::bind(std::move(*transaction),
                    boost::asio::error::operation_aborted));
      *transaction = {};
    }

    for (auto& weak_tunnel : tunnels_) {
      if (auto tunnel = weak_tunnel.lock()) { tunnel->cancel(); }
    }

    // The commands hold references to tunnels, which in turn refer to
    // us.
    lock_.reset();
  }

  void AsyncTransmit(const Request* request,
                     Reply* reply,
                     io::ErrorCallback user_handler) {
    // Keep track of the user's handler, so that it can be aborted if
    // we are destroyed first.
    auto transaction =
        std::make_shared<io::ErrorCallback>(std::move(user_handler));
    transactions_.push_back(transaction);

    auto handler = [weak = weak_from_this(), transaction](
        const base::error_code& ec) {
      auto self = weak.lock();
      if (!self || self->closed_) { return; }

      auto& transactions = self->transactions_;
      transactions.erase(
          std::remove(transactions.begin(), transactions.end(), transaction),
          transactions.end());

      (*transaction)(ec);
    };

    // If any of the requests need a response, then execute them one
    // after the other sequentially.
    const bool any_replies = [&]() {
      for (const auto& id_request : *request) {
        if (id_request.request.request_reply()) { return true; }
      }
      return false;
    }();

    if (reply) { reply->clear(); }

    if (any_replies) {
      SequenceRegister(*request, reply, std::move(handler));
    } else {
      // No replies, we can just send this out as one big block with
      // no reads whatsoever.
      lock_->Invoke([this, request](io::ErrorCallback handler_in) mutable {
          tx_frames_.resize(request->size());
          tx_frame_ptrs_.clear();

          for (size_t i = 0; i < request->size(); i++) {
            tx_frames_[i].source_id = this->options_.source_id;
            tx_frames_[i].dest_id = (*request)[i].id;
            BOOST_ASSERT(!(*request)[i].request.request_reply());
            tx_frames_[i].request_reply = false;
            tx_frames_[i].payload = (*request)[i].request.buffer();
            tx_frame_ptrs_.push_back(&tx_frames_[i]);
          }

          frame_stream_.AsyncWriteMultiple(
              tx_frame_ptrs_,
              [self=shared_from_this(), handler_in=std::move(handler_in)](
                  const auto& ec) mutable {
                handler_in(ec);
              });
      },
      std::move(handler));
    }
  }

  void SequenceRegister(const Request& request, Reply* reply,
                        io::ErrorCallback callback) {
    if (request.empty()) {
      boost::asio::post(
          executor_,
          std::bind(std::move(callback), base::error_code()));
      return;
    }

    auto this_request = request.front();
    auto remainder = std::vector<IdRequest>{request.begin() + 1, request.end()};

    auto next = [this, handler=std::move(callback), reply, remainder](
        const base::error_code& ec) mutable {
      if (ec) {
        boost::asio::post(
            executor_,
            std::bind(std::move(handler), ec));
      } else {
        this->SequenceRegister(remainder, reply, std::move(handler));
      }
    };

    // Do the first one in the list.
    AsyncRegister(this_request, reply, std::move(next));
  }

  void AsyncRegister(const IdRequest& request, Reply* reply,
                     io::ErrorCallback handler) {
    lock_->Invoke([this, request, reply](io::ErrorCallback handler_in) mutable {
        tx_frame_.source_id = this->options_.source_id;
        tx_frame_.dest_id = request.id;
        const bool request_reply = request.request.request_reply();
        tx_frame_.request_reply = request_reply;
        tx_frame_.payload = request.request.buffer();

        frame_stream_.AsyncWrite(
            &tx_frame_,
            [self=shared_from_this(), handler_in=std::move(handler_in),
             reply, request_reply](const auto& ec) mutable {
              self->HandleSingleWrite(
                  ec, std::move(handler_in), reply, request_reply);
            });
      },
      std::move(handler));
  }

  void HandleSingleWrite(const base::error_code& ec,
                         io::ErrorCallback handler,
                         Reply* reply,
                         bool request_reply) {
    if (closed_) { return; }

    if (!request_reply) {
      boost::asio::post(
          executor_,
          std::bind(std::move(handler), ec));
      return;
    }

    base::FailIf(ec);

    frame_stream_.AsyncRead(
        &rx_frame_, kDefaultTimeout,
        [self=shared_from_this(), reply, handler=std::move(handler)](
            const auto& ec) mutable {
          self->HandleRead(ec, reply, std::move(handler));
        });
  }


  void HandleRead(const base::error_code& ec, Reply* reply,
                  io::ErrorCallback handler) {
    if (closed_) { return; }

    // If we got a timeout, report that upstream.
    if (ec == boost::asio::error::operation_aborted) {
      boost::asio::post(
          executor_,
          std::bind(std::move(handler), ec));
      return;
    }

    base::FailIf(ec);

    // If this isn't from who we expected, just read again.
    if (rx_frame_.source_id != tx_frame_.dest_id ||
        rx_frame_.dest_id != tx_frame_.source_id) {
      frame_stream_.AsyncRead(
          &rx_frame_, kDefaultTimeout,
          [self=shared_from_this(), reply, handler=std::move(handler)](
              const auto& ec) mutable {
            self->HandleRead(ec, reply, std::move(handler));
          });
      return;
    }

    base::FastIStringStream stream(rx_frame_.payload);
    if (reply) {
      parsed_values_.clear();
      ParseRegisterReply(stream, &parsed_values_);
      for (const auto& parsed_value : parsed_values_) {
        reply->push_back(
            {rx_frame_.source_id,
                  parsed_value.first,
                  parsed_value.second});
      }
    }
    boost::asio::post(
        executor_,
        std::bind(std::move(handler), ec));
  }

  io::SharedStream MakeTunnel(uint8_t id, uint32_t channel,
                              const TunnelOptions& options) {
    tunnels_.erase(
        std::remove_if(tunnels_.begin(), tunnels_.end(),
                       [](const auto& weak) { return weak.expired(); }),
        tunnels_.end());

    auto tunnel = std::make_shared<Tunnel>(
        shared_from_this(), id, channel, options);
    tunnels_.push_back(tunnel);
    return std::make_shared<TunnelHolder>(tunnel);
  }

 private:
  class Tunnel : public io::AsyncStream,
                 public std::enable_shared_from_this<Tunnel> {
   public:
    Tunnel(std::shared_ptr<Impl> parent, uint8_t id, uint32_t channel,
           const TunnelOptions& options)
        : parent_(std::move(parent)),
          id_(id),
          channel_(channel),
          options_(options) {}

    ~Tunnel() override {}

    void async_read_some(io::MutableBufferSequence buffers,
                         io::ReadHandler handler) override {
      MJ_ASSERT(!read_context_);

      if (boost::asio::buffer_size(buffers) == 0) {
        // We're done!
        boost::asio::post(
            get_executor(),
            std::bind(std::move(handler), base::error_code(), 0));
        return;
      }

      if (parent_->closed_) {
        PostAborted(&handler);
        return;
      }

      auto ctx = std::make_shared<ReadContext>();
      ctx->handler = std::move(handler);
      ctx->buffers = std::move(buffers);
      read_context_ = ctx;

      // We create a local lambda to be the immediate callback, that
      // way the lock can be released in between polls.  Boy would
      // this ever be more clear if we could express it with
      // coroutines.

      read_nonce_ = parent_->lock_->Invoke(
          [self=shared_from_this(), ctx](io::SizeCallback handler) mutable {
            // Have we been canceled?
            if (ctx->canceled) {
              // We still need to release the lock.
              handler(boost::asio::error::operation_aborted, 0);
              return;
            }

            self->read_nonce_ = {};

            self->MakeFrame(boost::asio::buffer("", 0), 0, true);

            self->parent_->frame_stream_.AsyncWrite(
                &self->parent_->tx_frame_,
                [self, handler=std::move(handler), ctx](const auto& ec) mutable {
                  self->HandleRequestRead(ec, std::move(handler), ctx);
                });
          },
          [self=shared_from_this(), ctx](auto&& _1, auto&& _2) {
            self->MaybeRetry(_1, _2, ctx);
          });
    }

    void async_write_some(io::ConstBufferSequence buffers,
                          io::WriteHandler handler) override {
      MJ_ASSERT(!write_context_);

      if (boost::asio::buffer_size(buffers) == 0) {
        boost::asio::post(
            get_executor(),
            std::bind(std::move(handler), base::error_code(), 0));
        return;
      }

      if (parent_->closed_) {
        PostAborted(&handler);
        return;
      }

      auto ctx = std::make_shared<WriteContext>();
      ctx->handler = std::move(handler);
      ctx->buffers = std::move(buffers);
      write_context_ = ctx;

      write_nonce_ = parent_->lock_->Invoke(
          [self=shared_from_this(), ctx](
              io::WriteHandler inner_handler) mutable {
            // Have we been canceled?
            if (ctx->canceled) {
              // We still need to release the lock.
              inner_handler(boost::asio::error::operation_aborted, 0);
              return;
            }

            auto size = boost::asio::buffer_size(ctx->buffers);
            if (self->parent_->stream_properties_.max_size >= 0) {
              const int kVarUintSize = 1;
              const int kNeededOverhead = 3 * kVarUintSize;

              BOOST_ASSERT(kNeededOverhead <=
                           self->parent_->stream_properties_.max_size);
              size = std::min<size_t>(
                  size, self->parent_->stream_properties_.max_size -
                  kNeededOverhead);
            }
            self->MakeFrame(ctx->buffers, size, false);

            self->parent_->frame_stream_.AsyncWrite(
                &self->parent_->tx_frame_,
                [self, inner_handler = std::move(inner_handler), size](
                    auto&& ec) mutable {
                  if (ec) {
                    inner_handler(ec, 0);
                  } else {
                    inner_handler(ec, size);
                  }
                });
          },
          [self=shared_from_this(), ctx](auto&& ec, auto&& size) {
            if (ctx->canceled) { return; }

            self->write_context_ = {};
            self->write_nonce_ = {};
            ctx->handler(ec, size);
          });
    }

    boost::asio::any_io_executor get_executor() override {
      return parent_->executor_;
    }

    void cancel() override {
      // Any command which has not been started is removed.  For one
      // which has, the remaining steps will see that the context was
      // canceled, and do nothing but release the lock.
      if (read_context_) {
        read_context_->canceled = true;
        PostAborted(&read_context_->handler);
        read_context_ = {};
        if (parent_->lock_) { parent_->lock_->remove(read_nonce_); }
        read_nonce_ = {};
        poll_timer_.cancel();
      }

      if (write_context_) {
        write_context_->canceled = true;
        PostAborted(&write_context_->handler);
        write_context_ = {};
        if (parent_->lock_) { parent_->lock_->remove(write_nonce_); }
        write_nonce_ = {};
      }
    }

   private:
    template <typename Handler>
    void PostAborted(Handler* handler) {
      boost::asio::post(
          get_executor(),
          std::bind(std::move(*handler),
                    boost::asio::error::operation_aborted, 0));
      *handler = {};
    }

    void HandleRequestRead(const base::error_code& ec,
                           io::SizeCallback callback,
                           std::shared_ptr<ReadContext> ctx) {
      if (parent_->closed_) { return; }

      base::FailIf(ec);

      // If we have been canceled here, just keep going because we
      // still expect to hear from our previous write.

      // Now we need to try and read the response.
      parent_->frame_stream_.AsyncRead(
          &parent_->rx_frame_,
          kDefaultTimeout,
          [self=shared_from_this(), callback = std::move(callback), ctx](
              const auto& ec) mutable {
            self->HandleRead(ec, std::move(callback), ctx);
          });
    }

    void HandleRead(const base::error_code& ec,
                    io::SizeCallback callback,
                    std::shared_ptr<ReadContext> ctx) {
      if (ctx->canceled) {
        callback(boost::asio::error::operation_aborted, 0u);
        return;
      }

      if (ec == boost::asio::error::operation_aborted) {
        // We got a timeout.  Just wait our polling period and try again.
        callback({}, 0u);
        return;
      }

      // Verify the response came from who we expected it to, and was
      // addressed to us.
      auto& frame = parent_->rx_frame_;
      if (frame.source_id != this->id_ ||
          frame.dest_id != parent_->options_.source_id) {
        // Just retry.
        callback({}, 0u);
        return;
      }

      // Now, parse the response.
      base::FastIStringStream stream(frame.payload);
      ReadStream reader{stream};

      // For basically any error, we're just going to retry.
      const auto maybe_subframe = reader.ReadVaruint();
      if (!maybe_subframe) {
        callback({}, 0u);
        return;
      }

      if (*maybe_subframe != u32(Format::Subframe::kServerToClient)) {
        callback({}, 0u);
        return;
      }

      const auto maybe_channel = reader.ReadVaruint();
      if (!maybe_channel) {
        callback({}, 0u);
        return;
      }
      if (*maybe_channel != channel_) {
        callback({}, 0u);
        return;
      }

      const auto maybe_size = reader.ReadVaruint();
      if (!maybe_size) {
        callback({}, 0u);
        return;
      }

      if (*maybe_size > stream.remaining()) {
        callback({}, 0u);
        return;
      }

      // OK, we've got something.  buffer_copy returns the actual
      // number of bytes copied — clamped by both source and target —
      // and that, not *maybe_size, is what the user-visible byte
      // count must reflect.  Pre-fix, when the frame's payload was
      // larger than the user's buffer, ctx->bytes_read was inflated
      // past buffer_size and the user handler saw a size > the
      // buffer they owned.
      const size_t copied = boost::asio::buffer_copy(
          ctx->buffers,
          boost::asio::buffer(&frame.payload[stream.offset()],
                              *maybe_size));

      ctx->bytes_read += copied;

      // See if there is more waiting to be flushed out, in which
      // case, get it all before relinquishing to our final callback.
      if (parent_->frame_stream_.read_data_queued() &&
          copied < boost::asio::buffer_size(ctx->buffers)) {
        // Hmmm, we have more data available and room to put it.
        // This isn't possible unless either a slave was talking in
        // an unsolicited manner, or we actually got a response to a
        // previous request that had timed out, and our response is
        // still somewhere in the queue.  In any event, we'll want
        // to keep reading this to flush any data still on the
        // stream.

        auto offset_buffers =
            io::OffsetBufferSequence(ctx->buffers, copied);

        ctx->buffers = std::move(offset_buffers);

        HandleRequestRead(base::error_code(),
                          std::move(callback),
                          ctx);
        return;
      }

      callback({}, ctx->bytes_read);
    }

    void MakeFrame(io::ConstBufferSequence buffers, size_t size,
                   bool request_reply) {
      base::FastOStringStream stream;
      WriteStream writer{stream};

      writer.WriteVaruint(u32(Format::Subframe::kClientToServer));
      writer.WriteVaruint(channel_);

      writer.WriteVaruint(size);
      temp_data_.resize(size);
      boost::asio::buffer_copy(boost::asio::buffer(temp_data_.data(), size),
                               buffers);
      stream.write(std::string_view(temp_data_.data(), size));

      Frame& frame = parent_->tx_frame_;
      frame.source_id = parent_->options_.source_id;
      frame.dest_id = id_;
      frame.request_reply = request_reply;
      frame.payload = stream.str();
    }

    void MaybeRetry(const base::error_code& ec, size_t,
                    std::shared_ptr<ReadContext> ctx) {
      if (ctx->canceled) { return; }

      base::FailIf(ec);

      if (ctx->bytes_read > 0) {
        // No need to retry, we're done.
        boost::asio::post(
            parent_->executor_,
            std::bind(std::move(ctx->handler),
                      base::error_code(), ctx->bytes_read));
        read_context_ = {};
        return;
      }

      // Yep, we failed to get anything this time.  Wait our polling
      // period and try again.
      poll_timer_.expires_from_now(options_.poll_rate);
      poll_timer_.async_wait(
          [self = shared_from_this(), ctx](auto&& ec) {
            if (ctx->canceled) { return; }
            base::FailIf(ec);

            auto copy = std::move(ctx->handler);
            auto buffers = std::move(ctx->buffers);
            self->read_context_ = {};
            self->async_read_some(std::move(buffers), std::move(copy));
          });
    }

    const std::shared_ptr<Impl> parent_;
    const uint8_t id_;
    const uint32_t channel_;
    const TunnelOptions options_;

    io::DeadlineTimer poll_timer_{parent_->executor_};
    std::vector<char> temp_data_;

    io::ExclusiveCommand::Nonce read_nonce_;
    io::ExclusiveCommand::Nonce write_nonce_;
    std::shared_ptr<ReadContext> read_context_;
    std::shared_ptr<WriteContext> write_context_;
  };

  class TunnelHolder : public io::AsyncStream {
   public:
    TunnelHolder(std::shared_ptr<Tunnel> impl) : impl_(std::move(impl)) {}

    ~TunnelHolder() {
      cancel();
    }

    void async_read_some(io::MutableBufferSequence buffers,
                         io::ReadHandler handler) override {
      return impl_->async_read_some(buffers, std::move(handler));
    }

    void async_write_some(io::ConstBufferSequence buffers,
                          io::WriteHandler handler) override {
      return impl_->async_write_some(buffers, std::move(handler));
    }

    boost::asio::any_io_executor get_executor() override {
      return impl_->get_executor();
    }

    void cancel() override {
      impl_->cancel();
    }

   private:
    std::shared_ptr<Tunnel> impl_;
  };

  const Options options_;
  FrameStream& frame_stream_;
  const FrameStream::Properties stream_properties_{frame_stream_.properties()};
  boost::asio::any_io_executor executor_{frame_stream_.get_executor()};

  // This is only empty once we are closed.
  std::optional<io::ExclusiveCommand> lock_;
  bool closed_ = false;

  // The user's handler for each outstanding AsyncTransmit.
  std::vector<std::shared_ptr<io::ErrorCallback>> transactions_;
  std::vector<std::weak_ptr<Tunnel>> tunnels_;

  Frame rx_frame_;
  Frame tx_frame_;
  std::vector<Frame> tx_frames_;
  std::vector<const Frame*> tx_frame_ptrs_;
  std::vector<RegisterValue> parsed_values_;
};

StreamAsioClient::StreamAsioClient(FrameStream* stream, const Options& options)
    : impl_(std::make_shared<Impl>(stream, options)) {}

StreamAsioClient::~StreamAsioClient() {
  impl_->Close();
}

void StreamAsioClient::AsyncTransmit(
    const Request* request,
    Reply* reply,
    io::ErrorCallback handler) {
  impl_->AsyncTransmit(request, reply, std::move(handler));
}

io::SharedStream StreamAsioClient::MakeTunnel(
    uint8_t id, uint32_t channel, const TunnelOptions& options) {
  return impl_->MakeTunnel(id, channel, options);
}

}
}
