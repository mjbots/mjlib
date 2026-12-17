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

#pragma once

#include <algorithm>
#include <deque>
#include <memory>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/post.hpp>
#include <boost/noncopyable.hpp>

#include "mjlib/base/assert.h"

namespace mjlib {
namespace io {

/// Ensure that only one command is outstanding at a single time.
/// This is effectively a mutex in the asio callback world.
///
/// This may be destroyed at any time.  After that, no command will be
/// started, and completing one which was already started does nothing:
/// its handler will not be invoked.
class ExclusiveCommand : boost::noncopyable {
 public:
  ExclusiveCommand(const boost::asio::any_io_executor& executor)
      : executor_(executor) {}

  class Base : boost::noncopyable {
   public:
    virtual ~Base() {}
    virtual void Invoke() = 0;
  };

  using Nonce = std::shared_ptr<Base>;

  /// Invoke @p command when the resource is idle.
  ///
  /// Invoke @p handler will be passed to @p command when it is
  /// invoked.  This handler must be called when the operation is
  /// complete.
  template <typename Command, typename Handler>
  Nonce Invoke(Command command, Handler handler) {
    auto ptr = std::make_shared<Concrete<Command, Handler>>(
        this, alive_, std::move(command), std::move(handler));
    queued_.push_back(ptr);
    MaybeStart();
    return ptr;
  };

  boost::asio::any_io_executor get_executor() { return executor_; }

  std::size_t remove(Nonce nonce) {
    auto it = std::remove(queued_.begin(), queued_.end(), nonce);
    if (it == queued_.end()) {
      return 0;
    }
    queued_.erase(it, queued_.end());
    return 1;
  }

 private:
  void ItemDone() {
    MJ_ASSERT(waiting_);
    waiting_.reset();
    MaybeStart();
  }

  void MaybeStart() {
    if (waiting_) { return; }
    if (queued_.empty()) { return; }
    waiting_ = queued_.front();
    queued_.pop_front();
    boost::asio::post(
        executor_,
        [waiting=waiting_]() { waiting->Invoke(); });
  }

  template <typename Command, typename Handler>
  class Concrete
      : public Base,
        public std::enable_shared_from_this<Concrete<Command, Handler>> {
   public:
    Concrete(ExclusiveCommand* parent,
             std::weak_ptr<bool> parent_alive,
             Command command,
             Handler handler)
        : parent_(parent),
          parent_alive_(std::move(parent_alive)),
          command_(std::move(command)),
          handler_(std::move(handler)) {
    }

    ~Concrete() override {}

    void Invoke() override {
      if (parent_alive_.expired()) { return; }
      command_(HandlerWrapper(this->weak_from_this()));
    }

   private:
    class HandlerWrapper {
     public:
      HandlerWrapper(std::weak_ptr<Concrete> concrete)
          : concrete_(std::move(concrete)) {}

      template <typename... Args>
      void operator()(Args&&... args) {
        const auto concrete = concrete_.lock();
        if (!concrete || concrete->parent_alive_.expired()) { return; }

        concrete->handler_(std::forward<Args>(args)...);

        // The handler may have destroyed our parent.
        if (concrete->parent_alive_.expired()) { return; }

        auto* const parent = concrete->parent_;
        MJ_ASSERT(parent->waiting_);
        boost::asio::post(
            parent->get_executor(),
            [parent, alive = concrete->parent_alive_]() {
              if (alive.expired()) { return; }
              parent->ItemDone();
            });
      }

     private:
      std::weak_ptr<Concrete> concrete_;
    };

    bool called_ = false;
    ExclusiveCommand* const parent_;
    const std::weak_ptr<bool> parent_alive_;
    Command command_;
    Handler handler_;
  };

  boost::asio::any_io_executor executor_;
  std::shared_ptr<Base> waiting_;
  std::deque<std::shared_ptr<Base>> queued_;

  // Lifetime guard.  This must be last, so that it is destroyed
  // first.
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};
}
}
