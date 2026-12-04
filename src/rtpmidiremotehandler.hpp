/**
 * Real Time Protocol Music Instrument Digital Interface Daemon
 * Copyright (C) 2019-2023 David Moreno Montero <dmoreno@coralbits.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * SPDX-FileContributor: Ion Reguera <ion@stagelab.coop>
 */

#pragma once
#include "rtpmidid/signal.hpp"
#include <memory>
#include <vector>

namespace rtpmididns {
class midirouter_t;
class aseq_t;
class midipeer_t;

/**
 *
 */
class rtpmidi_remote_handler_t {
public:
  // When discover new peers, if same name, go to the same peer
  struct known_remote_peer_t {
    std::string name;
    std::shared_ptr<midipeer_t> alsawaiter;
  };

  rtpmidid::connection_t<const std::string &, const std::string &,
                         const std::string &, int>
      discover_connection;
  rtpmidid::connection_t<const std::string &, const std::string &,
                         const std::string &, int>
      remove_connection;

  std::shared_ptr<midirouter_t> router;
  std::shared_ptr<aseq_t> aseq;
  std::vector<known_remote_peer_t> peers;
  // N4: work deferred to the poller checks this first; it dies with the
  // handler, so a goodbye that arrives later touches nothing of it
  std::shared_ptr<bool> alive = std::make_shared<bool>(true);

  rtpmidi_remote_handler_t(std::shared_ptr<midirouter_t>,
                           std::shared_ptr<aseq_t>);

  void discover_peer(const std::string &name, const std::string &address,
                     const std::string &port, int interface = -1);
  void remove_peer(const std::string &name, const std::string &address,
                   const std::string &port, int interface = -1);

  // N4: remove an unannounced listener once its peer says goodbye or it has
  // had no session for its retention time
  void watch_goodbye(const std::shared_ptr<midipeer_t> &peer);
  known_remote_peer_t *find_peer(const std::string &name);
  void drop_discovered_endpoint(const std::string &name, int interface);

  bool check_if_add_peer(const std::string &name, const std::string &hostname,
                         const std::string &port);
};
} // namespace rtpmididns
