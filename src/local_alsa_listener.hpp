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
#include "aseq.hpp"
#include "midipeer.hpp"
#include "midirouter.hpp"
#include "rtpmidid/rtpclient.hpp"
#include "rtpmidid/signal.hpp"
#include "rtpmidid/utils.hpp"

namespace rtpmididns {

/**
 * @short A local ALSA port waiting for connections. When connected connects to
 * a remote rtpmidi.
 *
 * The connection is empty, but if we connect to this port, it does the
 * rtppeer creation and connect to the remote server.
 *
 * This is used both by mDNS, that creates and removes this port, and for
 * manually adding remote rtpmidi ports.
 */
class local_alsa_listener_t : public midipeer_t {
  NON_COPYABLE_NOR_MOVABLE(local_alsa_listener_t);

public:
  std::string local_udp_port = "0";
  std::string remote_name;
  std::string local_name;
  // N3 (1amfwm7fgu7): a discovered endpoint is one per (service, interface),
  // its address replaced in place when the service moves; interface -1 is an
  // endpoint given by hand ([connect_to], the control socket).
  struct endpoint_t {
    std::string hostname;
    std::string port;
    int interface = -1;
  };
  std::vector<endpoint_t> endpoints;
  // The live client, not owned (the router owns it and drops it when the port
  // loses its last subscriber): told when the endpoints change.
  std::weak_ptr<rtpmidid::rtpclient_t> rtpclient;
  // N4 (1amfwm7fgu7, D14): avahi removed the service while its session was up;
  // the last endpoint and the session stay. Its owner is told when the
  // listener should go: its peer said goodbye, or (Spec rev 8, Ion
  // 2026-12-04) it has had no session for `unannounced_retention`.
  bool unannounced = false;
  enum class gone_e { GOODBYE, NO_SESSION };
  std::function<void(gone_e)> on_gone_while_unannounced;
  rtpmidid::rtppeer_t::status_change_event_t::connection_t status_connection;
  // 30 min in the daemon; tests shorten it
  static std::chrono::milliseconds unannounced_retention; // NOLINT
  rtpmidid::poller_t::timer_t retention_timer;
  bool retention_armed = false;
  std::string hostname;
  std::string port;

  // For each ALSA port connected, when arrives to 0, it disconnects
  int connection_count = 0;
  uint8_t alsaport;
  std::shared_ptr<aseq_t> aseq;
  rtpmidid::connection_t<aseq_t::port_t, const std::string &>
      subscribe_connection;
  rtpmidid::connection_t<aseq_t::port_t> unsubscribe_connection;
  rtpmidid::connection_t<snd_seq_event_t *> alsamidi_connection;

  mididata_to_alsaevents_t mididata_decoder;
  mididata_to_alsaevents_t mididata_encoder;

  midipeer_id_t rtpmidiclientworker_peer_id = MIDIPEER_ID_INVALID;
  // std::shared_ptr<rtpmidid::rtpclient_t> rtpclient;
  rtpmidid::rtppeer_t::status_change_event_t status_change_event_connection;

  local_alsa_listener_t(const std::string &name, const std::string &hostname,
                        const std::string &port, std::shared_ptr<aseq_t> aseq,
                        const std::string &local_udp_port = "0",
                        int interface = -1);
  ~local_alsa_listener_t() override;

  void send_midi(midipeer_id_t from, const mididata_t &) override;
  const char *get_type() const override { return "local_alsa_listener_t"; }
  json_t status() override;

  void add_endpoint(const std::string &hostname, const std::string &port,
                    int interface = -1);
  // The service is gone from `interface`: its endpoint goes. Returns how many
  // discovered endpoints are left.
  size_t remove_discovered_endpoint(int interface);
  size_t discovered_endpoints() const;
  bool has_discovered_endpoint(int interface) const;
  bool has_endpoint_given_by_hand() const;
  // N4: this discovered endpoint (address, port and interface) is one of its
  bool has_discovered(const std::string &hostname, const std::string &port,
                      int interface) const;
  // the same, on any interface
  bool has_discovered_anywhere(const std::string &hostname,
                               const std::string &port) const;
  // its session is up with this address and port (the endpoint it reached,
  // which N3 may have replaced in `endpoints` meanwhile)
  bool session_at(const std::string &hostname, const std::string &port) const;
  // N4: its client has a session up (connected, clock sync answered)
  bool session_up() const;
  void mark_unannounced(int interface);
  // N5 (D15): its client checks the session now (one clock sync)
  void check_session();
  // N4: while unannounced with no session, the listener goes after
  // unannounced_retention unless the session or the service comes back
  void arm_retention();
  void disarm_retention();
  std::vector<rtpmidid::rtpclient_t::endpoint_t> client_endpoints() const;
  void endpoints_changed();
  void connect_to_remote_server(const std::string &portname);
  void disconnect_from_remote_server();

  json_t command(const std::string &cmd, const json_t &data) override;
};

} // namespace rtpmididns
