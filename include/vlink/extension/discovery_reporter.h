/*
 * Copyright (C) 2026 by Thun Lu. All rights reserved.
 * Author: Thun Lu <thun.lu@zohomail.cn>
 * Repo:   https://github.com/thun-res/vlink
 *  _    __   __      _           __
 * | |  / /  / /     (_) ____    / /__
 * | | / /  / /     / / / __ \  / //_/
 * | |/ /  / /___  / / / / / / / ,<
 * |___/  /_____/ /_/ /_/ /_/ /_/|_|
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/**
 * @file discovery_reporter.h
 * @brief Process-wide discovery broadcaster that advertises live VLink endpoints.
 *
 * @details
 * @c DiscoveryReporter is the announce side of the VLink discovery subsystem.  It runs
 * on a private @c MessageLoop and emits periodic UDP multicast (default @c 239.255.0.100)
 * payloads that describe every @c NodeImpl currently registered in the process: their
 * URLs, communication kind, host name, PID, application name and an optional CPU usage
 * sample.  New registrations schedule two incremental announcements on a shared
 * 20 ms timer.  Listeners on the network -- typically @c DiscoveryViewer instances
 * or the @c vlink-cli tool -- use these reports to rebuild a live endpoint topology.
 *
 * Discovery flow:
 *
 * @verbatim
 *   NodeImpl::init_ext()  ----> DiscoveryReporter::add()
 *                              |
 *                              v
 *                        +-----------+   periodic timer    UDP multicast
 *                        |  loop     | ------------------> 239.255.0.100
 *                        +-----------+
 *                              ^                                  |
 *                              |                                  v
 *   NodeImpl::deinit_ext() ----> remove()                    DiscoveryViewer
 * @endverbatim
 *
 * The process reporter is owned by the VLink runtime and is not exposed as a public
 * singleton.  @c add() and @c remove() are invoked automatically by
 * @c NodeImpl::init_ext() / @c NodeImpl::deinit_ext(); normal user code should rarely
 * touch this class directly.
 *
 * @par Example
 * @code
 * // Disable discovery entirely:
 * //   export VLINK_DISCOVERY_DISABLE=1
 *
 * // Advanced tooling may construct an explicit reporter instance.
 * vlink::DiscoveryReporter reporter;
 * reporter.async_run();
 * @endcode
 *
 * @note Discovery rides on a dedicated UDP socket and is independent of any VLink
 * transport backend (intra/shm/dds/zenoh/...).  Set @c VLINK_DISCOVERY_DISABLE=1 to
 * disable the runtime-owned reporter for a given process.  Each report is multicast once
 * through the interface chosen by the system route; @c VLINK_DISCOVERY_IP (comma or space
 * separated addresses) sends one report per listed address,
 * @c VLINK_DISCOVERY_NATIVE=1 limits it to loopback and @c VLINK_DISCOVERY_DOMAIN shifts the
 * discovery port to isolate the channel.  Nodes registered with @c discovery.native=1
 * use a separate loopback socket with multicast TTL zero regardless of these interface
 * settings.  Their scope is captured by @c add() and retained until @c remove().
 */

#pragma once

#include <memory>
#include <string>

#include "../base/macros.h"
#include "../base/message_loop.h"

namespace vlink {

class NodeImpl;

/**
 * @class DiscoveryReporter
 * @brief Periodic multicast broadcaster of the process's active VLink endpoints.
 */
class VLINK_EXPORT DiscoveryReporter : public MessageLoop {
 public:
  /**
   * @brief Builds the reporter, opens its UDP socket and arms the periodic timer.
   *
   * @details
   * The @c MessageLoop is left idle; callers are responsible for calling @c async_run().
   * The runtime-owned process reporter does this automatically.
   */
  DiscoveryReporter();

  /**
   * @brief Stops the loop and releases the UDP socket.
   *
   * @details
   * An offline notification is only emitted when offline reporting is compiled in; the
   * default build omits it.
   */
  ~DiscoveryReporter() override;

  /**
   * @brief Reloads discovery interfaces from the environment.
   */
  void reload();

  /**
   * @brief Registers a node for incremental announcements and periodic full reports.
   *
   * @details
   * Invoked automatically by @c NodeImpl::init_ext().  The reporter reads @p node
   * asynchronously.  When registering manually, call @c remove() before destroying
   * the node or changing its URL, role or serialization metadata.  With profiling
   * enabled, use a single reporter per node because full reports reset its sample.
   *
   * @param node Node endpoint to track.
   */
  void add(NodeImpl* node);

  /**
   * @brief Unregisters a node so that subsequent broadcasts exclude it.
   *
   * @details
   * Invoked automatically by @c NodeImpl::deinit_ext().
   *
   * @param node Node endpoint to drop.
   */
  void remove(NodeImpl* node);

 protected:
  size_t get_max_task_count() const override;

  uint32_t get_max_elapsed_time() const override;

  void on_begin() override;

  void on_end() override;

 private:
  void rebuild_message(bool changes_only);

  void send_report(bool changes_only = false);

  void send_offline();

  static const std::string& get_host_name();

  static const std::string& get_app_name();

  struct Impl;
  std::unique_ptr<Impl> impl_;

  VLINK_DISALLOW_COPY_AND_ASSIGN(DiscoveryReporter)
};

}  // namespace vlink
