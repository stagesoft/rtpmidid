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

#include "rtpmidiremotehandler.hpp"
#include "factory.hpp"
#include "local_alsa_listener.hpp"
#include "midirouter.hpp"
#include "rtpmidid/mdns_rtpmidi.hpp"
#include "rtpmidid/poller.hpp"
#include "settings.hpp"

// Do nothing or redefine DEBUG0 to DEBUG
#define DEBUG0(...)

namespace rtpmididns {
extern std::shared_ptr<::rtpmidid::mdns_rtpmidi_t> mdns;

rtpmidi_remote_handler_t::rtpmidi_remote_handler_t(
    std::shared_ptr<midirouter_t> router_, std::shared_ptr<aseq_t> aseq_)
    : router(router_), aseq(aseq_) {

  // N1: the library hands on the address avahi resolved (and the interface,
  // used by N3), never the host name.
  // N1: the library hands on the address avahi resolved, and the interface
  // it was seen on (N3); never the host name. M2: nothing thrown here leaves
  // the avahi callback.
  discover_connection = rtpmididns::mdns->discover_event.connect(
      [this](const std::string &name, const std::string &address,
             const std::string &port, int interface) {
        try {
          discover_peer(name, address, port, interface);
        } catch (const std::exception &exc) {
          ERROR("Discovered peer={} not added: {}", name, exc.what());
        }
      });

  remove_connection = rtpmididns::mdns->remove_event.connect(
      [this](const std::string &name, const std::string &address,
             const std::string &port, int interface) {
        try {
          remove_peer(name, address, port, interface);
        } catch (const std::exception &exc) {
          ERROR("Removing peer={}: {}", name, exc.what());
        }
      });
}

void rtpmidi_remote_handler_t::discover_peer(const std::string &name,
                                             const std::string &address,
                                             const std::string &port,
                                             int interface) {
  std::string fullname = FMT::format("{}:{}/{}", address, port, name);

  if (!check_if_add_peer(name, address, port)) {
    INFO("Not adding peer=\"{}\", as "
         "requested by settings",
         fullname);
    return;
  }
  INFO("Discover peer=\"{}\" on interface {}", fullname, interface);

  // N4 (Spec rev 8): one discovered endpoint is served by one listener. avahi
  // renames a service whose name another host also announces ("X" -> "X #1"),
  // in either order (REMOVE then NEW, or NEW then REMOVE); a second listener
  // for the same endpoint would open a second session and deliver every
  // message twice.
  known_remote_peer_t *named = nullptr;
  known_remote_peer_t *holder = nullptr;
  bool by_session = false;
  for (auto &peer : peers) {
    if (peer.name == name) {
      named = &peer;
      continue;
    }
    auto *waiter = dynamic_cast<local_alsa_listener_t *>(peer.alsawaiter.get());
    if (!waiter)
      continue;
    // an unannounced one may have lost this interface's endpoint to an
    // earlier REMOVE (seen on two interfaces): the same server is matched by
    // its address and port on any interface. The first such record wins over
    // a listener matched by its session only.
    if (waiter->has_discovered(address, port, interface) ||
        (waiter->unannounced &&
         waiter->has_discovered_anywhere(address, port))) {
      if (!holder || by_session) {
        holder = &peer;
        by_session = false;
      }
    } else if (!holder && waiter->session_at(address, port)) {
      // a listener whose name moved elsewhere (N3) while its session stayed
      // here serves this endpoint still
      holder = &peer;
      by_session = true;
    }
  }
  if (holder) {
    auto *served =
        dynamic_cast<local_alsa_listener_t *>(holder->alsawaiter.get());
    // Matched by its session only: its discovered endpoints elsewhere are the
    // export that took its old name on another host, not this one. They are
    // handed to a listener of their own once this endpoint is served.
    std::vector<local_alsa_listener_t::endpoint_t> displaced;
    const std::string displaced_name = holder->name;
    if (by_session)
      for (auto &endpoint : served->endpoints)
        if (endpoint.interface >= 0 &&
            !(endpoint.hostname == address && endpoint.port == port))
          displaced.push_back(endpoint);
    auto rehome = [&] {
      for (auto &endpoint : displaced)
        if (endpoint.interface != interface)
          served->remove_discovered_endpoint(endpoint.interface);
      for (auto &endpoint : displaced) {
        INFO("Service \"{}\" at {}:{} on interface {} is another export than "
             "the session of \"{}\" at {}:{}: it gets a listener of its own",
             displaced_name, endpoint.hostname, endpoint.port,
             endpoint.interface, name, address, port);
        discover_peer(displaced_name, endpoint.hostname, endpoint.port,
                      endpoint.interface);
      }
    };
    if (named) {
      // the name is not moved onto an endpoint another listener serves: its
      // own endpoint on this interface goes, and the listener with it when
      // nothing else is left
      INFO("Service \"{}\" now at {}:{} on interface {}, which \"{}\" already "
           "serves: not served twice; its endpoint there goes from \"{}\"",
           name, address, port, interface, holder->name, name);
      const auto holder_peer = holder->alsawaiter;
      drop_discovered_endpoint(name, interface);
      holder = nullptr;
      for (auto &peer : peers)
        if (peer.alsawaiter == holder_peer)
          holder = &peer;
      if (!holder)
        return;
      if (find_peer(name)) {
        // the name keeps its listener elsewhere: the holder keeps its own
        // name, but its endpoint is announced (no retention for it). One
        // matched by its session only keeps its endpoints as they are: they
        // are its name's, and its session goes on until it ends
        if (!by_session)
          served->add_endpoint(address, port, interface);
        return;
      }
      // the newest name announced at an endpoint is its name: the holder
      // takes it, announced or not (avahi will not announce it again)
    }
    if (served->has_endpoint_given_by_hand()) {
      // its events come under the new name from now on; the listener keeps
      // the name it was given ([connect_to])
      INFO("Service \"{}\" at {}:{} on interface {} is served by \"{}\", "
           "given by hand: it keeps that name",
           name, address, port, interface, served->remote_name);
      holder->name = name;
      served->add_endpoint(address, port, interface);
      rehome();
      return;
    }
    INFO("Service renamed: \"{}\" -> \"{}\" ({}:{} on interface {}); its "
         "listener, session and ALSA port (still named \"{}\") kept",
         holder->name, name, address, port, interface, holder->name);
    holder->name = name;
    served->remote_name = name;
    served->add_endpoint(address, port, interface); // announced again, if not
    rehome();
    return;
  }
  if (named) {
    local_alsa_listener_t *alsawaiter =
        dynamic_cast<local_alsa_listener_t *>(named->alsawaiter.get());
    // N3: one endpoint per interface, replaced when the service moves.
    if (alsawaiter)
      alsawaiter->add_endpoint(address, port, interface);
    DEBUG("Reuse peer=\"{}\"", fullname);
    return;
  }

  DEBUG("New peer=\"{}\"", fullname);
  std::shared_ptr<midipeer_t> peer;
  try {
    peer = rtpmididns::make_local_alsa_listener(router, name, address, port,
                                                aseq, "0", interface);
  } catch (const std::exception &exc) {
    // M2: no port, no listener: that peer gets none.
    ERROR("Discovered peer=\"{}\" gets no ALSA port: {}", fullname,
          exc.what());
    return;
  }
  if (router->add_peer(peer) == MIDIPEER_ID_INVALID)
    return;
  watch_gone(peer);
  peers.push_back(known_remote_peer_t{name, peer});
}

// N4: an unannounced listener goes when its peer says goodbye, or when it has
// had no session for its retention time; after the event that told it (the
// client is still inside its own handling then).
void rtpmidi_remote_handler_t::watch_gone(
    const std::shared_ptr<midipeer_t> &peer) {
  auto *alsawaiter = dynamic_cast<local_alsa_listener_t *>(peer.get());
  if (!alsawaiter)
    return;
  std::weak_ptr<midipeer_t> weak = peer;
  std::weak_ptr<bool> handler_alive = alive;
  alsawaiter->on_gone_while_unannounced =
      [this, weak, handler_alive](local_alsa_listener_t::gone_e why) {
        rtpmidid::poller.call_later([this, weak, handler_alive, why] {
          if (handler_alive.expired())
            return; // the handler is gone (the daemon's end, a test's end)
          auto live = weak.lock();
          if (!live)
            return;
          for (auto I = peers.begin(); I != peers.end(); ++I) {
            if (I->alsawaiter != live)
              continue;
            auto *waiter = dynamic_cast<local_alsa_listener_t *>(live.get());
            if (!waiter || !waiter->unannounced)
              return;
            if (why == local_alsa_listener_t::gone_e::NO_SESSION &&
                waiter->session_up())
              return; // it came back meanwhile
            const char *reason =
                why == local_alsa_listener_t::gone_e::GOODBYE
                    ? "it said goodbye"
                    : "no session for its retention time";
            if (waiter->has_endpoint_given_by_hand()) {
              // also [connect_to]: it stays; only the discovered endpoints go
              waiter->unannounced = false;
              waiter->disarm_retention();
              std::vector<int> discovered;
              for (auto &endpoint : waiter->endpoints)
                if (endpoint.interface >= 0)
                  discovered.push_back(endpoint.interface);
              for (int interface : discovered)
                waiter->remove_discovered_endpoint(interface);
              INFO("Remote peer {}: not announced and {}; kept, it was given "
                   "by hand",
                   I->name, reason);
              return;
            }
            INFO("Remove remote peer {} / midipeer {}: not announced and {}",
                 I->name, live->peer_id, reason);
            router->remove_peer(live->peer_id);
            peers.erase(I);
            return;
          }
        });
      };
}

rtpmidi_remote_handler_t::known_remote_peer_t *
rtpmidi_remote_handler_t::find_peer(const std::string &name) {
  for (auto &peer : peers)
    if (peer.name == name)
      return &peer;
  return nullptr;
}

// The listener's discovered endpoint on `interface` goes; the listener too
// when nothing else is left (not when it was also given by hand).
void rtpmidi_remote_handler_t::drop_discovered_endpoint(const std::string &name,
                                                        int interface) {
  for (auto I = peers.begin(); I != peers.end(); ++I) {
    if (I->name != name)
      continue;
    auto *waiter = dynamic_cast<local_alsa_listener_t *>(I->alsawaiter.get());
    if (waiter && (waiter->remove_discovered_endpoint(interface) > 0 ||
                   waiter->has_endpoint_given_by_hand())) {
      if (waiter->discovered_endpoints() == 0) {
        waiter->unannounced = false;
        waiter->disarm_retention();
      }
      return;
    }
    INFO("Remove remote peer {} / midipeer {}", I->name,
         I->alsawaiter->peer_id);
    router->remove_peer(I->alsawaiter->peer_id);
    peers.erase(I);
    return;
  }
}

// N3: the browser's REMOVE takes that interface's endpoint away; when no
// discovered endpoint is left, the listener goes. N4 (D14): not while its
// session is up (the service's record expired while the network was away;
// avahi then reports REMOVE and asks no more), nor when it was also given by
// hand ([connect_to]).
void rtpmidi_remote_handler_t::remove_peer(const std::string &name,
                                           const std::string &address,
                                           const std::string &port,
                                           int interface) {
  DEBUG("Remove peer: name=\"{}\" address={}:{} interface={}", name, address,
        port, interface);
  // A discovered endpoint has its interface; -1 would match only the
  // endpoints given by hand, which discovery never removes (N4).
  if (interface < 0)
    return;
  for (auto I = peers.begin(); I != peers.end(); ++I) {
    if (I->name != name)
      continue;
    local_alsa_listener_t *alsawaiter =
        dynamic_cast<local_alsa_listener_t *>(I->alsawaiter.get());
    if (alsawaiter && alsawaiter->has_discovered_endpoint(interface) &&
        alsawaiter->discovered_endpoints() == 1 &&
        alsawaiter->session_up()) {
      alsawaiter->mark_unannounced(interface);
      // N5 (D15): a server that stopped (a restart sends no goodbye) loses it
      // now; one that is still there answers and keeps it
      alsawaiter->check_session();
      return;
    }
    if (alsawaiter && alsawaiter->remove_discovered_endpoint(interface) > 0) {
      INFO("Remote peer {}: endpoint on interface {} removed, {} left", name,
           interface, alsawaiter->discovered_endpoints());
      return;
    }
    if (alsawaiter && alsawaiter->has_endpoint_given_by_hand()) {
      INFO("Remote peer {}: no longer announced; kept, it was given by hand",
           name);
      return;
    }
    INFO("Remove remote peer {} / midipeer {}", I->name,
         I->alsawaiter->peer_id);
    router->remove_peer(I->alsawaiter->peer_id);
    peers.erase(I);
    return;
  }
}

bool rtpmidi_remote_handler_t::check_if_add_peer(const std::string &name,
                                                 const std::string &hostname,
                                                 const std::string &port) {
  if (settings.rtpmidi_discover.enabled == false) {
    return false;
  }

  std::string fullname = FMT::format("{}:{} - {}", hostname, port, name);
  DEBUG0("Checking if we should add peer: fullname=\"{}\"", fullname);
  bool match_negative = std::regex_search(
      fullname, settings.rtpmidi_discover.name_negative_regex);
  DEBUG0("Match negative: {}", match_negative);
  if (match_negative) {
    return false;
  }

  bool match_positive = std::regex_search(
      fullname, settings.rtpmidi_discover.name_positive_regex);
  DEBUG0("Match positive: {}", match_positive);
  if (match_positive) {
    return true;
  }
  return false;
}

} // namespace rtpmididns
