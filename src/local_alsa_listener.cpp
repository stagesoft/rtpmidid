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

#include "local_alsa_listener.hpp"
#include <algorithm>
#include "aseq.hpp"
#include "rtpmidid/exceptions.hpp"
#include "factory.hpp"
#include "json.hpp"
#include "local_alsa_peer.hpp"
#include "mididata.hpp"
#include "rtpmidid/iobytes.hpp"
#include "rtpmidid/rtpclient.hpp"

namespace rtpmididns {
std::chrono::milliseconds local_alsa_listener_t::unannounced_retention =
    std::chrono::minutes(30); // NOLINT

local_alsa_listener_t::local_alsa_listener_t(const std::string &name_,
                                             const std::string &hostname_,
                                             const std::string &port_,
                                             std::shared_ptr<aseq_t> aseq_,
                                             const std::string &local_udp_port,
                                             int interface)
    : local_udp_port(local_udp_port), remote_name(name_), aseq(aseq_) {

  add_endpoint(hostname_, port_, interface);

  // M2: no port, no listener (the caller decides what that means: the peer gets
  // none, the control socket reports an error, the start fails).
  const int created = aseq->create_port(remote_name);
  if (created < 0)
    throw rtpmidid::exception("Could not create the ALSA port for {}: {}",
                              remote_name, snd_strerror(created));
  alsaport = uint8_t(created);
  subscribe_connection = aseq->subscribe_event[alsaport].connect(
      [this](aseq_t::port_t from, const std::string &name) {
        connection_count++;
        DEBUG("ALSA subscribed event from {} to {}. count {}", from, name,
              connection_count);
        if (connection_count == 1)
          connect_to_remote_server(name);
      });
  unsubscribe_connection =
      aseq->unsubscribe_event[alsaport].connect([this](aseq_t::port_t from) {
        // The connection count is giving me problems as the connection is
        // sending two events, but disconnect only one. I could check  for
        // duplicates but I decided to count again here
        //
        // connection_count--;
        //

        connection_count = 0;
        auto myport = aseq_t::port_t{aseq->client_id, alsaport};
        aseq->for_connections(myport, [&](const aseq_t::port_t &port) {
          DEBUG("Still connected from {} <> {}", myport, port);
          connection_count++;
        });

        DEBUG("ALSA unsubscribed from {} to {}, connection count: {}", from,
              this->remote_name, connection_count);
        if (connection_count <= 0)
          disconnect_from_remote_server();
      });
  alsamidi_connection =
      aseq->midi_event[alsaport].connect([this](snd_seq_event_t *ev) {
        rtpmidid::io_bytes_static<1024> data;
        auto datawriter = rtpmidid::io_bytes_writer(data);
        mididata_decoder.ev_to_mididata_f(
            ev, datawriter, [this](const mididata_t &mididata) {
              router->send_midi(peer_id, mididata);
            });
      });
}

local_alsa_listener_t::~local_alsa_listener_t() {
  // its client's last events (removed below) must not reach a listener that
  // is going
  status_connection.disconnect();
  retention_timer.disable();
  if (aseq) {
    aseq->remove_port(alsaport);
  }
  INFO("Remove ALSA port: {}, peer_id: {}", alsaport, peer_id);
  if (router && rtpmidiclientworker_peer_id != MIDIPEER_ID_INVALID) {
    router->remove_peer(rtpmidiclientworker_peer_id);
    rtpmidiclientworker_peer_id = MIDIPEER_ID_INVALID;
  }
}

void local_alsa_listener_t::add_endpoint(const std::string &hostname,
                                         const std::string &port,
                                         int interface) {
  DEBUG("Added endpoint for alsawaiter: {}, hostname: {}, port: {}, "
        "interface: {}",
        remote_name, hostname, port, interface);
  // N5 (D15): a service announced again may be a new server process that
  // knows nothing of the session: it is checked once the endpoint is in place.
  struct check_after_t {
    local_alsa_listener_t *listener;
    bool due;
    ~check_after_t() {
      if (due)
        listener->check_session();
    }
  } check_after{this, false};
  if (interface >= 0 && unannounced) {
    unannounced = false;
    disarm_retention();
    check_after.due = true;
    INFO("Service announced again: {} ({}:{} on interface {})", remote_name,
         hostname, port, interface);
  }

  for (auto &endpoint : endpoints) {
    if (interface >= 0 && endpoint.interface == interface) {
      if (endpoint.hostname == hostname && endpoint.port == port)
        return;
      INFO("{}: endpoint on interface {} moved {}:{} -> {}:{}", remote_name,
           interface, endpoint.hostname, endpoint.port, hostname, port);
      endpoint.hostname = hostname;
      endpoint.port = port;
      endpoints_changed();
      return;
    }
    if (endpoint.interface == interface && endpoint.hostname == hostname &&
        endpoint.port == port) {
      DEBUG("Endpoint {}:{} already known", hostname, port);
      return;
    }
  }
  endpoints.push_back(endpoint_t{hostname, port, interface});
  endpoints_changed();
}

size_t local_alsa_listener_t::remove_discovered_endpoint(int interface) {
  auto before = endpoints.size();
  endpoints.erase(std::remove_if(endpoints.begin(), endpoints.end(),
                                 [interface](const endpoint_t &endpoint) {
                                   return endpoint.interface == interface;
                                 }),
                  endpoints.end());
  if (endpoints.size() != before)
    endpoints_changed();
  return discovered_endpoints();
}

size_t local_alsa_listener_t::discovered_endpoints() const {
  size_t count = 0;
  for (auto &endpoint : endpoints)
    count += endpoint.interface >= 0;
  return count;
}

bool local_alsa_listener_t::has_discovered_endpoint(int interface) const {
  for (auto &endpoint : endpoints)
    if (endpoint.interface >= 0 && endpoint.interface == interface)
      return true;
  return false;
}

bool local_alsa_listener_t::has_endpoint_given_by_hand() const {
  for (auto &endpoint : endpoints)
    if (endpoint.interface < 0)
      return true;
  return false;
}

bool local_alsa_listener_t::has_discovered(const std::string &hostname,
                                           const std::string &port,
                                           int interface) const {
  if (interface < 0)
    return false;
  for (auto &endpoint : endpoints)
    if (endpoint.interface == interface && endpoint.hostname == hostname &&
        endpoint.port == port)
      return true;
  return false;
}

bool local_alsa_listener_t::has_discovered_anywhere(
    const std::string &hostname, const std::string &port) const {
  for (auto &endpoint : endpoints)
    if (endpoint.interface >= 0 && endpoint.hostname == hostname &&
        endpoint.port == port)
      return true;
  return false;
}

bool local_alsa_listener_t::session_at(const std::string &hostname,
                                       const std::string &port) const {
  auto client = rtpclient.lock();
  return client && client->peer.is_connected() &&
         client->resolve_next_dns_endpoint.hostname == hostname &&
         client->resolve_next_dns_endpoint.port == port;
}

void local_alsa_listener_t::arm_retention() {
  if (retention_armed)
    return;
  retention_armed = true;
  INFO("No session with {}, which is not announced: it goes in {} s unless "
       "the session or its service comes back",
       remote_name,
       std::chrono::duration_cast<std::chrono::seconds>(unannounced_retention)
           .count());
  retention_timer =
      rtpmidid::poller.add_timer_event(unannounced_retention, [this] {
        retention_armed = false;
        if (unannounced && !session_up() && on_gone_while_unannounced)
          on_gone_while_unannounced(gone_e::NO_SESSION);
      });
}

void local_alsa_listener_t::disarm_retention() {
  if (!retention_armed)
    return;
  retention_armed = false;
  retention_timer.disable();
}

bool local_alsa_listener_t::session_up() const {
  auto client = rtpclient.lock();
  return client && client->peer.is_connected();
}

void local_alsa_listener_t::mark_unannounced(int interface) {
  unannounced = true;
  for (auto &endpoint : endpoints) {
    if (endpoint.interface == interface) {
      INFO("Service no longer announced: {}; session kept at {}:{}",
           remote_name, endpoint.hostname, endpoint.port);
      return;
    }
  }
  INFO("Service no longer announced: {}; session kept", remote_name);
}

void local_alsa_listener_t::check_session() {
  if (auto client = rtpclient.lock())
    client->check_session();
}

std::vector<rtpmidid::rtpclient_t::endpoint_t>
local_alsa_listener_t::client_endpoints() const {
  std::vector<rtpmidid::rtpclient_t::endpoint_t> ret;
  for (auto &endpoint : endpoints)
    ret.push_back({endpoint.hostname, endpoint.port});
  return ret;
}

// A live client gets the new endpoints for its next attempt (a session that
// is up stays); a client that has gone meanwhile is simply not told.
void local_alsa_listener_t::endpoints_changed() {
  if (auto client = rtpclient.lock())
    client->replace_server_addresses(client_endpoints());
}

void local_alsa_listener_t::connect_to_remote_server(
    const std::string &portname) {
  if (endpoints.size() == 0) {
    WARNING("Unknown endpoints for this alsa waiter. Dont know where to "
            "connect.");
    connection_count = 0;
    aseq->disconnect_port(alsaport);
    return;
  }

  // External index, in the future if first connection fails, try next
  // and so on. If all fail then real fail.
  local_name = portname;
  auto rtpclient = std::make_shared<rtpmidid::rtpclient_t>(portname);

  rtpmidiclientworker_peer_id =
      router->add_peer(make_network_rtpmidi_client(rtpclient));
  router->connect(rtpmidiclientworker_peer_id, peer_id);
  router->connect(peer_id, rtpmidiclientworker_peer_id);

  rtpclient->local_base_port_str = local_udp_port;
  this->rtpclient = rtpclient;
  // N4: an unannounced peer that says goodbye is gone; the owner removes this
  // listener (later, not inside the client's own event). One whose session is
  // lost otherwise has unannounced_retention to come back.
  status_connection = rtpclient->peer.status_change_event.connect(
      [this](rtpmidid::rtppeer_t::status_e status) {
        if (!unannounced)
          return;
        if (status ==
            rtpmidid::rtppeer_t::status_e::DISCONNECTED_PEER_DISCONNECTED) {
          if (on_gone_while_unannounced)
            on_gone_while_unannounced(gone_e::GOODBYE);
          return;
        }
        if (status == rtpmidid::rtppeer_t::status_e::CONNECTED)
          disarm_retention();
        else if (status & rtpmidid::rtppeer_t::status_e::DISCONNECTED)
          arm_retention();
      });
  rtpclient->add_server_addresses(client_endpoints());
}

void local_alsa_listener_t::disconnect_from_remote_server() {
  DEBUG("Disconnect from remote server at {}:{}", hostname, port);
  router->remove_peer(rtpmidiclientworker_peer_id);
  // rtpclient = nullptr; // for me, this is dead
  local_name = "";
  // N4: no subscriber, no session: an unannounced listener then waits for
  // its service no longer than one whose session was lost (R6)
  if (unannounced)
    arm_retention();
}

void local_alsa_listener_t::send_midi(midipeer_id_t from,
                                      const mididata_t &data) {
  mididata_t mididata{data};
  mididata_encoder.mididata_to_evs_f(mididata, [this](snd_seq_event_t *ev) {
    snd_seq_ev_set_source(ev, alsaport);
    snd_seq_ev_set_subs(ev); // to all subscribers
    snd_seq_ev_set_direct(ev);
    auto result = snd_seq_event_output(aseq->seq, ev);
    if (result < 0) {
      ERROR("Error: {}", snd_strerror(result));
      snd_seq_drop_input(aseq->seq);
      snd_seq_drop_output(aseq->seq);
    }
    result = snd_seq_drain_output(aseq->seq);
    if (result < 0) {
      ERROR("Error: {}", snd_strerror(result));
      snd_seq_drop_input(aseq->seq);
      snd_seq_drop_output(aseq->seq);
    }
  });
}

json_t local_alsa_listener_t::status() {
  json_t jendpoints;
  for (auto &endpoint : endpoints) {
    jendpoints.push_back(json_t{{"hostname", endpoint.hostname},
                                {"port", endpoint.port},
                                {"interface", endpoint.interface}});
  }
  std::string status;
  if (connection_count > 0)
    status = "CONNECTED";
  else
    status = "WAITING";

  return json_t{
      //
      {"name",
       FMT::format("{} <-> {}", local_name == "" ? "[WATING]" : local_name,
                   remote_name)},
      {"endpoints", jendpoints},
      {"connection_count", connection_count},
      {"status", status}
      //
  };
}

json_t local_alsa_listener_t::command(const std::string &cmd,
                                      const json_t &data) {
  if (cmd == "add_endpoint") {
    std::string hostname = data["hostname"];
    std::string port;
    if (data["port"].is_number()) {
      port = std::to_string(data["port"].get<int>());
    } else {
      port = data["port"];
    }
    add_endpoint(hostname, port);
    return json_t{"ok"};
  }
  if (cmd == "remove_endpoint") {
    std::string hostname = data["hostname"];
    std::string port;
    if (data["port"].is_number()) {
      port = std::to_string(data["port"].get<int>());
    } else {
      port = data["port"];
    }
    for (auto it = endpoints.begin(); it != endpoints.end(); ++it) {
      if (it->hostname == hostname && it->port == port) {
        DEBUG("Removing endpoint {}:{} from {}", hostname, port, remote_name);
        endpoints.erase(it);
        endpoints_changed();
        return json_t{"ok"};
      }
    }
    ERROR("Try to remove endpoint {}:{} but not found", hostname, port);
    return json_t{"error", "Endpoint not found"};
  }
  if (cmd == "help") {
    return json_t{{
        {{"name", "add_endpoint"},
         {"description", "Add an endpoint to connect to"}},
        {{"name", "remove_endpoint"},
         {"description", "Remove an endpoint to connect to"}},
    }};
  }

  return midipeer_t::command(cmd, data);
}
} // namespace rtpmididns
