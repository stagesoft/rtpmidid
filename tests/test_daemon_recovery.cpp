// SPDX-FileCopyrightText: 2026 Stagelab Coop SCCL
// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileContributor: Ion Reguera <ion@stagelab.coop>
//
// RTP-MIDI session recovery in the daemon (ClickUp 1amfwm7fgu7, step 4; the
// ALSA port leak 1amfwm7h80b): N3, M1, M2.
//
// They need a sequencer and skip where there is none, as test_midirouter does.
// Discovery is driven by firing the library's discover and remove events by
// hand: the avahi client is closed as soon as it is made, so that nothing on
// the real network reaches the test. Network sessions use loopback only.

#include "../src/aseq.hpp"
#include "../src/control_socket.hpp"
#include "../src/factory.hpp"
#include "../src/hwautoannounce.hpp"
#include "../src/local_alsa_listener.hpp"
#include "../src/local_alsa_peer.hpp"
#include "../src/midirouter.hpp"
#include "../src/network_rtpmidi_multi_listener.hpp"
#include "../src/rtpmidiremotehandler.hpp"
#include "../src/settings.hpp"
#include "../tests/test_case.hpp"
#include "test_utils.hpp"
#include <memory>
#include <rtpmidid/mdns_rtpmidi.hpp>
#include <rtpmidid/poller.hpp>
#include <rtpmidid/rtpclient.hpp>
#include <rtpmidid/rtpserver.hpp>
#include <unistd.h>

using namespace std::chrono_literals;

namespace rtpmididns {
// NOLINTNEXTLINE
settings_t settings;
// NOLINTNEXTLINE
std::shared_ptr<::rtpmidid::mdns_rtpmidi_t> mdns;
const char *VERSION = "TEST"; // NOLINT
} // namespace rtpmididns

static void run_for(std::chrono::milliseconds time) {
  const auto deadline = std::chrono::steady_clock::now() + time;
  while (std::chrono::steady_clock::now() < deadline)
    rtpmidid::poller.wait(10ms);
}

static std::shared_ptr<rtpmididns::aseq_t> open_aseq(const char *name) {
  try {
    return std::make_shared<rtpmididns::aseq_t>(name);
  } catch (rtpmididns::alsa_connect_exception &exc) {
    ERROR("ALSA CONNECT EXCEPTION: {}", exc.what());
    INFO("Skipping test as ALSA is not available.");
    return nullptr;
  }
}

// The library's discovery events, with no avahi behind them.
static void discovery_without_avahi() {
  if (!rtpmididns::mdns) {
    rtpmididns::mdns = std::make_shared<rtpmidid::mdns_rtpmidi_t>();
    rtpmididns::mdns->close_avahi();
    rtpmididns::mdns->reconnect_timer.disable();
  }
}

// Make ports until the sequencer refuses one: returns how many were made.
static int exhaust_ports(rtpmididns::aseq_t &aseq, int &last) {
  int made = 0;
  for (int i = 0; i < 1024; i++) {
    last = aseq.create_port(FMT::format("filler {}", i));
    if (last < 0)
      break;
    made++;
  }
  return made;
}

template <typename T>
static int count_peers(rtpmididns::midirouter_t &router) {
  int count = 0;
  router.for_each_peer<T>([&](T *) { count++; });
  return count;
}

static rtpmididns::local_alsa_listener_t *
find_listener(rtpmididns::midirouter_t &router, const std::string &name) {
  rtpmididns::local_alsa_listener_t *found = nullptr;
  router.for_each_peer<rtpmididns::local_alsa_listener_t>(
      [&](rtpmididns::local_alsa_listener_t *peer) {
        if (peer->remote_name == name)
          found = peer;
      });
  return found;
}

// The router and its peers hold each other (AC4): a test that ends without
// clearing them leaves its clients running on the shared poller, where they
// would meet the next test's servers and events.
static void forget_peers(rtpmididns::rtpmidi_remote_handler_t &handler,
                         rtpmididns::midirouter_t &router) {
  handler.peers.clear();
  router.clear();
}

static rtpmidid::io_bytes_managed invitation(const char *token,
                                             const char *ssrc) {
  return hex_to_bin(std::string("FF FF 'IN' 0000 0002 ") + token + " " + ssrc +
                    " 'node' 00");
}

// ---------------------------------------------------------------------- M2

// The convention the daemon relies on, pinned: alsa-lib reports a port it
// cannot make as a negative number (the sequencer has a limit per client).
void create_port_reports_a_failure_as_a_negative_number() {
  auto aseq = open_aseq("rtpm-test-ports");
  if (!aseq)
    return;
  int last = 0;
  const int made = exhaust_ports(*aseq, last);
  INFO("ports made before the refusal: {}; the refusal: {}", made, last);
  ASSERT_GT(made, 0);
  ASSERT_LT(last, 0);
}

// A discovered peer whose ALSA port cannot be made gets none: no listener,
// and nothing thrown out of the (avahi) callback.
void a_discovered_peer_without_a_port_gets_no_listener() {
  auto aseq = open_aseq("rtpm-test-discovery");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  int last = 0;
  exhaust_ports(*aseq, last);

  rtpmididns::mdns->discover_event("svc", "127.0.0.1", "5004", 1);
  INFO("listeners after the discovery: {}; known peers: {}",
       count_peers<rtpmididns::local_alsa_listener_t>(*router),
       handler.peers.size());
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_listener_t>(*router), 0);
  ASSERT_EQUAL(handler.peers.size(), size_t(0));
}

void a_port_that_cannot_be_made_gives_the_control_socket_an_error() {
  auto aseq = open_aseq("rtpm-test-control");
  if (!aseq)
    return;
  rtpmididns::settings.control_filename =
      FMT::format("/tmp/rtpm-test-control-{}.sock", getpid());
  rtpmididns::control_socket_t control;
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  control.router = router;
  control.aseq = aseq;
  int last = 0;
  exhaust_ports(*aseq, last);

  auto reply = control.parse_command(
      R"({"id": 1, "method": "connect", "params": ["peer", "127.0.0.1", 5004]})");
  INFO("control socket reply: {}", reply);
  ASSERT_TRUE(reply.find("error") != std::string::npos);
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_listener_t>(*router), 0);

  auto created = control.parse_command(
      R"({"id": 2, "method": "router.create", "params": {"type": "local_alsa_peer_t", "name": "x"}})");
  INFO("router.create reply: {}", created);
  ASSERT_TRUE(created.find("error") != std::string::npos);
  unlink(rtpmididns::settings.control_filename.c_str());
}

// The start-up ports (Network Export, Announcements, a [connect_to] listener)
// throw, so that setup() fails the start with status 1, as any setup error.
void the_start_up_ports_fail_the_start() {
  auto aseq = open_aseq("rtpm-test-startup");
  if (!aseq)
    return;
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  int last = 0;
  exhaust_ports(*aseq, last);

  bool export_threw = false;
  try {
    rtpmididns::make_local_alsa_multi_listener("Network Export", aseq);
  } catch (const std::exception &) {
    export_threw = true;
  }
  bool announcements_threw = false;
  try {
    rtpmididns::HwAutoAnnounce announce(aseq, router);
  } catch (const std::exception &) {
    announcements_threw = true;
  }
  bool connect_to_threw = false;
  try {
    rtpmididns::make_local_alsa_listener(router, "controller", "127.0.0.1",
                                         "5004", aseq, "0");
  } catch (const std::exception &) {
    connect_to_threw = true;
  }
  INFO("threw: export {}, announcements {}, [connect_to] {}", export_threw,
       announcements_threw, connect_to_threw);
  ASSERT_TRUE(export_threw);
  ASSERT_TRUE(announcements_threw);
  ASSERT_TRUE(connect_to_threw);
  ASSERT_EQUAL(router->add_peer(nullptr), rtpmididns::MIDIPEER_ID_INVALID);
}

// An incoming session whose ALSA port cannot be made is refused, after its
// CONNECTED event has returned; the server is left with no session.
void a_session_without_a_port_is_refused_after_its_event() {
  auto aseq = open_aseq("rtpm-test-session");
  if (!aseq)
    return;
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  auto listener = std::make_shared<rtpmididns::network_rtpmidi_multi_listener_t>(
      "test-server", "0", aseq);
  router->add_peer(listener);
  int last = 0;
  exhaust_ports(*aseq, last);

  test_client_t control(0, listener->server.port());
  test_client_t midi(control.local_port + 1, listener->server.port() + 1);
  control.send(invitation("00 12 34 00", "00 BE EF 00"));
  midi.send(invitation("00 12 34 00", "00 BE EF 00"));
  run_for(300ms);
  INFO("sessions on the server after the refusal: {}; ALSA peers: {}",
       listener->server.peers.size(),
       count_peers<rtpmididns::local_alsa_peer_t>(*router));
  ASSERT_EQUAL(listener->server.peers.size(), size_t(0));
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_peer_t>(*router), 0);
}

// ---------------------------------------------------------------------- M1

// The announce server's listener makes one ALSA port per session, however
// many CONNECTED events the library fires for it; the port goes with the
// session.
void a_second_connected_makes_no_port() {
  auto aseq = open_aseq("rtpm-test-m1");
  if (!aseq)
    return;
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  auto listener = std::make_shared<rtpmididns::network_rtpmidi_multi_listener_t>(
      "test-server", "0", aseq);
  router->add_peer(listener);

  test_client_t control(0, listener->server.port());
  test_client_t midi(control.local_port + 1, listener->server.port() + 1);
  control.send(invitation("00 12 34 00", "00 BE EF 00"));
  midi.send(invitation("00 12 34 00", "00 BE EF 00"));
  run_for(200ms);
  ASSERT_EQUAL(listener->server.peers.size(), size_t(1));
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_peer_t>(*router), 1);

  auto peer = listener->server.peers.front().peer;
  listener->server.status_change_event(peer, rtpmidid::rtppeer_t::CONNECTED);
  midi.send(invitation("00 12 34 00", "00 BE EF 00")); // a repeated IN
  run_for(200ms);
  INFO("ALSA peers after a second CONNECTED and a repeated IN: {}",
       count_peers<rtpmididns::local_alsa_peer_t>(*router));
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_peer_t>(*router), 1);

  // A session ends when it has said goodbye on both of its ports.
  control.send(hex_to_bin("FF FF 'BY' 0000 0002 00 12 34 00 00 BE EF 00"));
  midi.send(hex_to_bin("FF FF 'BY' 0000 0002 00 12 34 00 00 BE EF 00"));
  run_for(200ms);
  INFO("ALSA peers after the goodbye: {}",
       count_peers<rtpmididns::local_alsa_peer_t>(*router));
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_peer_t>(*router), 0);
  ASSERT_EQUAL(listener->sessions.size(), size_t(0));
}

// ---------------------------------------------------------------------- N3

// A service whose address changes keeps one endpoint per interface, with the
// new address; a second interface is a second endpoint; a REMOVE takes only
// its interface's endpoint, and the listener goes with the last one.
void a_moved_service_keeps_one_endpoint_per_interface() {
  auto aseq = open_aseq("rtpm-test-n3");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;

  mdns.discover_event("svc", "10.0.0.1", "5004", 2);
  auto *listener = find_listener(*router, "svc");
  ASSERT_TRUE(listener != nullptr);
  mdns.discover_event("svc", "10.0.0.2", "5004", 2);
  INFO("endpoints after the move: {} ({})", listener->endpoints.size(),
       listener->endpoints[0].hostname);
  ASSERT_EQUAL(listener->endpoints.size(), size_t(1));
  ASSERT_EQUAL(listener->endpoints[0].hostname, std::string("10.0.0.2"));

  mdns.discover_event("svc", "10.0.1.2", "5004", 3);
  ASSERT_EQUAL(listener->endpoints.size(), size_t(2));

  mdns.remove_event("svc", "10.0.0.2", "5004", 2);
  ASSERT_TRUE(find_listener(*router, "svc") != nullptr);
  ASSERT_EQUAL(listener->endpoints.size(), size_t(1));
  ASSERT_EQUAL(listener->endpoints[0].interface, 3);

  mdns.remove_event("svc", "10.0.1.2", "5004", 3);
  ASSERT_TRUE(find_listener(*router, "svc") == nullptr);
  ASSERT_EQUAL(handler.peers.size(), size_t(0));
}

// A live client is handed the new endpoint; once it has gone, a move or a
// REMOVE does not touch it.
void a_live_client_is_handed_the_new_endpoint() {
  auto aseq = open_aseq("rtpm-test-n3-client");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;
  rtpmidid::rtpserver_t first("first", "0");
  rtpmidid::rtpserver_t second("second", "0");

  mdns.discover_event("svc", "127.0.0.1", std::to_string(first.port()), 2);
  auto *listener = find_listener(*router, "svc");
  ASSERT_TRUE(listener != nullptr);
  listener->connect_to_remote_server("svc-local");
  auto client = listener->rtpclient.lock();
  ASSERT_TRUE(client != nullptr);
  run_for(300ms);
  ASSERT_TRUE(client->peer.is_connected());

  mdns.discover_event("svc", "127.0.0.1", std::to_string(second.port()), 2);
  ASSERT_EQUAL(client->address_port_known.size(), size_t(1));
  INFO("the client's endpoint after the move: {}",
       client->address_port_known.front().port);
  ASSERT_EQUAL(client->address_port_known.front().port,
               std::to_string(second.port()));
  ASSERT_TRUE(client->peer.is_connected()); // the session that is up stays

  client.reset();
  listener->disconnect_from_remote_server();
  run_for(100ms);
  ASSERT_TRUE(listener->rtpclient.expired());
  mdns.discover_event("svc", "127.0.0.1", std::to_string(first.port()), 2);
  mdns.remove_event("svc", "127.0.0.1", std::to_string(first.port()), 2);
  ASSERT_TRUE(find_listener(*router, "svc") == nullptr);
  forget_peers(handler, *router);
}

// ---------------------------------------------------------------------- N4

// avahi reports REMOVE when a service's record expires on this box (its
// refresh queries were lost while the network was away): a session that is up
// is not ended by it. The listener keeps its endpoint, unannounced; a NEW for
// it makes it announced again, on the same listener.
void a_remove_with_a_session_up_keeps_it() {
  auto aseq = open_aseq("rtpm-test-n4-keep");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;
  rtpmidid::rtpserver_t server("server", "0");
  const auto port = std::to_string(server.port());

  mdns.discover_event("svc", "127.0.0.1", port, 2);
  auto *listener = find_listener(*router, "svc");
  ASSERT_TRUE(listener != nullptr);
  listener->connect_to_remote_server("svc-local");
  auto client = listener->rtpclient.lock();
  ASSERT_TRUE(client != nullptr);
  run_for(300ms);
  ASSERT_TRUE(client->peer.is_connected());

  mdns.remove_event("svc", "127.0.0.1", port, 2);
  ASSERT_TRUE(find_listener(*router, "svc") == listener);
  ASSERT_TRUE(listener->unannounced);
  ASSERT_EQUAL(listener->endpoints.size(), size_t(1));
  run_for(300ms);
  ASSERT_TRUE(client->peer.is_connected()); // the session goes on

  mdns.discover_event("svc", "127.0.0.1", port, 2);
  ASSERT_FALSE(listener->unannounced);
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_listener_t>(*router), 1);
  ASSERT_EQUAL(handler.peers.size(), size_t(1));
  ASSERT_TRUE(client->peer.is_connected());
  forget_peers(handler, *router);
}

// An unannounced listener whose peer says goodbye goes (after the event that
// told it); a REMOVE with no session up removes the listener as before.
void an_unannounced_listener_goes_with_its_peers_goodbye() {
  auto aseq = open_aseq("rtpm-test-n4-bye");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;
  auto server = std::make_unique<rtpmidid::rtpserver_t>("server", "0");
  const auto port = std::to_string(server->port());

  mdns.discover_event("svc", "127.0.0.1", port, 2);
  auto *listener = find_listener(*router, "svc");
  ASSERT_TRUE(listener != nullptr);
  listener->connect_to_remote_server("svc-local");
  run_for(300ms);
  ASSERT_TRUE(listener->session_up());
  mdns.remove_event("svc", "127.0.0.1", port, 2);
  ASSERT_TRUE(listener->unannounced);

  server.reset(); // its sessions say goodbye
  run_for(300ms);
  ASSERT_TRUE(find_listener(*router, "svc") == nullptr);
  ASSERT_EQUAL(handler.peers.size(), size_t(0));

  // no session: a REMOVE removes it
  mdns.discover_event("idle", "127.0.0.1", "9", 2);
  ASSERT_TRUE(find_listener(*router, "idle") != nullptr);
  mdns.remove_event("idle", "127.0.0.1", "9", 2);
  ASSERT_TRUE(find_listener(*router, "idle") == nullptr);
  forget_peers(handler, *router);
}

// A listener also given by hand ([connect_to] of the same name, as test2's
// `controller`) is not removed by a REMOVE: only its discovered endpoint goes.
void a_listener_given_by_hand_outlives_a_remove() {
  auto aseq = open_aseq("rtpm-test-n4-hand");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;

  auto peer = rtpmididns::make_local_alsa_listener(router, "ctl", "127.0.0.1",
                                                   "9", aseq, "0", -1);
  ASSERT_TRUE(router->add_peer(peer) != rtpmididns::MIDIPEER_ID_INVALID);
  mdns.discover_event("ctl", "127.0.0.1", "9", 2);
  auto *listener = find_listener(*router, "ctl");
  ASSERT_TRUE(listener != nullptr);
  ASSERT_EQUAL(listener->endpoints.size(), size_t(2));

  mdns.remove_event("ctl", "127.0.0.1", "9", 2);
  ASSERT_TRUE(find_listener(*router, "ctl") == listener);
  ASSERT_EQUAL(listener->endpoints.size(), size_t(1));
  ASSERT_EQUAL(listener->endpoints[0].interface, -1);
  forget_peers(handler, *router);
}

// ---------------------------------------------------------------------- N5

// A server killed or restarted sends no goodbye: its sessions are forgotten
// without a BY (rtpserver_t's destructor says goodbye only to connected ones).
static void kill_without_goodbye(std::unique_ptr<rtpmidid::rtpserver_t> &server) {
  for (auto &session : server->peers)
    if (session.peer)
      session.peer->status = rtpmidid::rtppeer_t::NOT_CONNECTED;
  server.reset();
}

// A REMOVE that N4 keeps checks the session at once: a server that restarted
// (a new process on the same port, which knows no such session) loses it a
// tick later and the client opens one with the new process; it does not wait
// for ten unanswered clock syncs.
void a_remove_checks_the_session_and_a_restarted_server_gets_a_new_one() {
  auto aseq = open_aseq("rtpm-test-n5-remove");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;
  auto server = std::make_unique<rtpmidid::rtpserver_t>("server", "0");
  const auto port = std::to_string(server->port());

  mdns.discover_event("svc", "127.0.0.1", port, 2);
  auto *listener = find_listener(*router, "svc");
  ASSERT_TRUE(listener != nullptr);
  listener->connect_to_remote_server("svc-local");
  auto client = listener->rtpclient.lock();
  ASSERT_TRUE(client != nullptr);
  client->tick = 100ms;
  run_for(300ms);
  ASSERT_TRUE(client->peer.is_connected());

  kill_without_goodbye(server);
  rtpmidid::rtpserver_t restarted("server", port);
  mdns.remove_event("svc", "127.0.0.1", port, 2);
  ASSERT_TRUE(listener->unannounced);
  run_for(700ms);
  ASSERT_EQUAL(restarted.peers.size(), size_t(1)); // a session with the new one
  ASSERT_TRUE(client->peer.is_connected());
  ASSERT_TRUE(find_listener(*router, "svc") == listener);
  forget_peers(handler, *router);
}

// A service announced again is checked too; a server that is still there
// answers and keeps its session (no new one is opened).
void an_announce_again_checks_the_session() {
  auto aseq = open_aseq("rtpm-test-n5-announce");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;
  auto server = std::make_unique<rtpmidid::rtpserver_t>("server", "0");
  const auto port = std::to_string(server->port());

  mdns.discover_event("svc", "127.0.0.1", port, 2);
  auto *listener = find_listener(*router, "svc");
  ASSERT_TRUE(listener != nullptr);
  listener->connect_to_remote_server("svc-local");
  auto client = listener->rtpclient.lock();
  ASSERT_TRUE(client != nullptr);
  client->tick = 100ms;
  run_for(300ms);
  ASSERT_TRUE(client->peer.is_connected());

  mdns.remove_event("svc", "127.0.0.1", port, 2); // checked: it answers
  run_for(700ms);
  ASSERT_TRUE(client->peer.is_connected());
  ASSERT_EQUAL(server->peers.size(), size_t(1));
  ASSERT_FALSE(client->quick_check);

  kill_without_goodbye(server);
  rtpmidid::rtpserver_t restarted("server", port);
  mdns.discover_event("svc", "127.0.0.1", port, 2);
  ASSERT_FALSE(listener->unannounced);
  run_for(700ms);
  ASSERT_EQUAL(restarted.peers.size(), size_t(1));
  ASSERT_TRUE(client->peer.is_connected());
  forget_peers(handler, *router);
}

// Code review R3 (N3): one server address seen on two interfaces is two
// entries. avahi's REMOVE on one leaves the other, and each says its own
// interface. R9: a control-socket removal that matches nothing says nothing
// (it used to say interface -1, which matched the endpoints given by hand).
// No sequencer needed.
void a_remove_on_one_interface_leaves_the_same_address_on_another() {
  discovery_without_avahi();
  auto &mdns = *rtpmididns::mdns;
  mdns.remote_announcements.clear();
  std::vector<int> removed;
  auto on_remove = mdns.remove_event.connect(
      [&](const std::string &, const std::string &, const std::string &,
          int interface) { removed.push_back(interface); });

  mdns.discovered_remote({"svc", "10.0.0.2", 5004, 2});
  mdns.discovered_remote({"svc", "10.0.0.2", 5004, 3});
  ASSERT_EQUAL(mdns.remote_announcements.size(), size_t(2));

  mdns.removed_remote("svc", 2);
  INFO("after the REMOVE on interface 2: events {}, entries {}",
       removed.size(), mdns.remote_announcements.size());
  ASSERT_EQUAL(removed.size(), size_t(1));
  ASSERT_EQUAL(removed[0], 2);
  ASSERT_EQUAL(mdns.remote_announcements.size(), size_t(1));
  ASSERT_EQUAL(mdns.remote_announcements[0].interface, 3);

  mdns.removed_remote("svc", 3);
  ASSERT_EQUAL(removed.size(), size_t(2));
  ASSERT_EQUAL(removed[1], 3);
  ASSERT_TRUE(mdns.remote_announcements.empty());

  mdns.remove_announcement("svc", "10.0.0.9", 5004); // nothing matches
  ASSERT_EQUAL(removed.size(), size_t(2));
}

// ------------------------------------------------------- N4, Spec rev 8

// The retention time, shortened for one test and put back however it ends.
struct short_retention_t {
  std::chrono::milliseconds saved =
      rtpmididns::local_alsa_listener_t::unannounced_retention;
  explicit short_retention_t(std::chrono::milliseconds time) {
    rtpmididns::local_alsa_listener_t::unannounced_retention = time;
  }
  ~short_retention_t() {
    rtpmididns::local_alsa_listener_t::unannounced_retention = saved;
  }
};

// A session to `server` through a discovered listener named `name`, up.
static rtpmididns::local_alsa_listener_t *
up_listener(rtpmididns::midirouter_t &router, const char *name,
            rtpmidid::rtpserver_t &server, std::chrono::milliseconds tick) {
  auto &mdns = *rtpmididns::mdns;
  mdns.discover_event(name, "127.0.0.1", std::to_string(server.port()), 2);
  auto *listener = find_listener(router, name);
  if (!listener)
    return nullptr;
  listener->connect_to_remote_server(std::string(name) + "-local");
  if (auto client = listener->rtpclient.lock())
    client->tick = tick;
  run_for(300ms);
  return listener->session_up() ? listener : nullptr;
}

// avahi renames a service whose name another host also announces: REMOVE
// "svc", then NEW "svc #1" at the same address and port (test2, 2026-12-04).
// The unannounced listener takes the new name; no second session is opened.
void a_renamed_service_keeps_its_listener_and_session() {
  auto aseq = open_aseq("rtpm-test-n4-rename");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;
  rtpmidid::rtpserver_t server("server", "0");
  const auto port = std::to_string(server.port());

  auto *listener = up_listener(*router, "svc", server, 1000ms);
  ASSERT_TRUE(listener != nullptr);
  mdns.remove_event("svc", "127.0.0.1", port, 2);
  ASSERT_TRUE(listener->unannounced);
  mdns.discover_event("svc #1", "127.0.0.1", port, 2);
  run_for(300ms);
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_listener_t>(*router), 1);
  ASSERT_EQUAL(handler.peers.size(), size_t(1));
  ASSERT_TRUE(find_listener(*router, "svc #1") == listener);
  ASSERT_FALSE(listener->unannounced);
  ASSERT_EQUAL(server.peers.size(), size_t(1));
  ASSERT_TRUE(listener->session_up());
  forget_peers(handler, *router);
}

// The same rename, the new name heard first: NEW "svc #1", then REMOVE "svc".
void a_rename_heard_first_keeps_one_listener() {
  auto aseq = open_aseq("rtpm-test-n4-rename-first");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;
  rtpmidid::rtpserver_t server("server", "0");
  const auto port = std::to_string(server.port());

  auto *listener = up_listener(*router, "svc", server, 1000ms);
  ASSERT_TRUE(listener != nullptr);
  mdns.discover_event("svc #1", "127.0.0.1", port, 2);
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_listener_t>(*router), 1);
  ASSERT_TRUE(find_listener(*router, "svc #1") == listener);
  mdns.remove_event("svc", "127.0.0.1", port, 2);
  run_for(300ms);
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_listener_t>(*router), 1);
  ASSERT_EQUAL(handler.peers.size(), size_t(1));
  ASSERT_FALSE(listener->unannounced);
  ASSERT_EQUAL(server.peers.size(), size_t(1));
  ASSERT_TRUE(listener->session_up());
  forget_peers(handler, *router);
}

// A name announced again at an endpoint another listener already serves is
// not moved onto it (test2, 2026-12-04: two sessions to one export, every
// quarter frame twice): its own endpoint goes, and the listener with it; the
// serving listener takes the name (code review: the newest name wins).
void a_name_is_not_moved_onto_an_endpoint_another_listener_serves() {
  auto aseq = open_aseq("rtpm-test-n4-served");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;
  rtpmidid::rtpserver_t one("one", "0");
  rtpmidid::rtpserver_t two("two", "0");

  auto *a = up_listener(*router, "a", one, 1000ms);
  auto *b = up_listener(*router, "b", two, 1000ms);
  ASSERT_TRUE(a != nullptr && b != nullptr);
  mdns.remove_event("b", "127.0.0.1", std::to_string(two.port()), 2);
  ASSERT_TRUE(b->unannounced);
  mdns.discover_event("b", "127.0.0.1", std::to_string(one.port()), 2);
  run_for(300ms);
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_listener_t>(*router), 1);
  ASSERT_TRUE(find_listener(*router, "b") == a);
  ASSERT_TRUE(find_listener(*router, "a") == nullptr);
  ASSERT_EQUAL(one.peers.size(), size_t(1));
  ASSERT_TRUE(a->session_up());
  forget_peers(handler, *router);
}

// An unannounced listener whose session is lost and does not come back goes
// after its retention time (30 min in the daemon; Ion, 2026-12-04), instead of
// inviting a dead endpoint forever; one whose service is announced again in
// time stays.
void an_unannounced_listener_with_no_session_goes_after_its_retention() {
  auto aseq = open_aseq("rtpm-test-n4-retention");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;
  short_retention_t retention(800ms);

  auto gone = std::make_unique<rtpmidid::rtpserver_t>("gone", "0");
  const auto gone_port = std::to_string(gone->port());
  auto *listener = up_listener(*router, "gone", *gone, 100ms);
  ASSERT_TRUE(listener != nullptr);
  kill_without_goodbye(gone);
  mdns.remove_event("gone", "127.0.0.1", gone_port, 2); // N5: lost a tick later
  run_for(400ms);
  ASSERT_TRUE(find_listener(*router, "gone") == listener); // not yet
  run_for(1000ms);
  ASSERT_TRUE(find_listener(*router, "gone") == nullptr);
  ASSERT_EQUAL(handler.peers.size(), size_t(0));

  auto back = std::make_unique<rtpmidid::rtpserver_t>("back", "0");
  const auto back_port = std::to_string(back->port());
  listener = up_listener(*router, "back", *back, 100ms);
  ASSERT_TRUE(listener != nullptr);
  kill_without_goodbye(back);
  mdns.remove_event("back", "127.0.0.1", back_port, 2);
  run_for(400ms);
  mdns.discover_event("back", "127.0.0.1", back_port, 2); // announced again
  run_for(1400ms);
  ASSERT_TRUE(find_listener(*router, "back") == listener);
  ASSERT_FALSE(listener->unannounced);

  forget_peers(handler, *router);
}

// Code review (Spec rev 8): a service seen on two interfaces, both REMOVEd
// (the last one kept, N4), then renamed: the NEW on the interface whose
// endpoint went first still finds the listener, by its address and port.
void a_rename_across_two_interfaces_keeps_one_listener() {
  auto aseq = open_aseq("rtpm-test-n6-two-ifs");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;
  rtpmidid::rtpserver_t server("server", "0");
  const auto port = std::to_string(server.port());

  auto *listener = up_listener(*router, "svc", server, 1000ms);
  ASSERT_TRUE(listener != nullptr);
  mdns.discover_event("svc", "127.0.0.1", port, 3);
  ASSERT_EQUAL(listener->discovered_endpoints(), size_t(2));
  mdns.remove_event("svc", "127.0.0.1", port, 2);
  mdns.remove_event("svc", "127.0.0.1", port, 3);
  ASSERT_TRUE(listener->unannounced);
  mdns.discover_event("svc #1", "127.0.0.1", port, 2);
  mdns.discover_event("svc #1", "127.0.0.1", port, 3);
  run_for(300ms);
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_listener_t>(*router), 1);
  ASSERT_TRUE(find_listener(*router, "svc #1") == listener);
  ASSERT_EQUAL(listener->discovered_endpoints(), size_t(2));
  ASSERT_EQUAL(server.peers.size(), size_t(1));
  forget_peers(handler, *router);
}

// Code review: a listener also given by hand keeps its configured name
// through a rename, and the events under the new name still reach it.
void a_listener_given_by_hand_follows_a_rename() {
  auto aseq = open_aseq("rtpm-test-n6-hand");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;
  rtpmidid::rtpserver_t server("server", "0");
  const auto port = std::to_string(server.port());

  auto peer = rtpmididns::make_local_alsa_listener(router, "ctl", "127.0.0.1",
                                                   port, aseq, "0", -1);
  ASSERT_TRUE(router->add_peer(peer) != rtpmididns::MIDIPEER_ID_INVALID);
  auto *listener = up_listener(*router, "ctl", server, 1000ms);
  ASSERT_TRUE(listener != nullptr);
  mdns.remove_event("ctl", "127.0.0.1", port, 2);
  ASSERT_TRUE(listener->unannounced);
  mdns.discover_event("ctl #1", "127.0.0.1", port, 2);
  ASSERT_FALSE(listener->unannounced);
  ASSERT_TRUE(find_listener(*router, "ctl") == listener); // its own name
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_listener_t>(*router), 1);
  mdns.remove_event("ctl #1", "127.0.0.1", port, 2);
  ASSERT_TRUE(listener->unannounced); // the event under the new name reached it
  ASSERT_TRUE(listener->session_up());
  forget_peers(handler, *router);
}

// Code review: a name heard at an endpoint whose listener is still announced
// under its old name (NEW "b", then REMOVE "a"): that listener takes "b", so
// "b" is not lost when "a" goes.
void a_new_name_heard_before_the_old_ones_remove_is_kept() {
  auto aseq = open_aseq("rtpm-test-n6-new-first");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;
  rtpmidid::rtpserver_t one("one", "0");
  rtpmidid::rtpserver_t two("two", "0");
  const auto one_port = std::to_string(one.port());

  auto *a = up_listener(*router, "a", one, 1000ms);
  auto *b = up_listener(*router, "b", two, 1000ms);
  ASSERT_TRUE(a != nullptr && b != nullptr);
  mdns.discover_event("b", "127.0.0.1", one_port, 2);
  run_for(300ms);
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_listener_t>(*router), 1);
  ASSERT_TRUE(find_listener(*router, "b") == a);
  mdns.remove_event("a", "127.0.0.1", one_port, 2); // the old name: nothing
  ASSERT_FALSE(a->unannounced);
  ASSERT_EQUAL(handler.peers.size(), size_t(1));
  ASSERT_EQUAL(handler.peers[0].name, std::string("b"));
  ASSERT_TRUE(a->session_up());
  forget_peers(handler, *router);
}

// Code review (external): a name whose listener keeps an endpoint on another
// interface is announced at the endpoint an unannounced listener serves: that
// listener is announced again (its retention ends), under its own name.
void an_endpoint_announced_under_a_busy_name_is_announced() {
  auto aseq = open_aseq("rtpm-test-n6-busy-name");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;
  rtpmidid::rtpserver_t one("one", "0");
  rtpmidid::rtpserver_t two("two", "0");
  const auto one_port = std::to_string(one.port());

  auto *a = up_listener(*router, "a", one, 1000ms);
  auto *b = up_listener(*router, "b", two, 1000ms);
  ASSERT_TRUE(a != nullptr && b != nullptr);
  mdns.discover_event("b", "127.0.0.1", std::to_string(two.port()), 3);
  mdns.remove_event("a", "127.0.0.1", one_port, 2);
  ASSERT_TRUE(a->unannounced);
  mdns.discover_event("b", "127.0.0.1", one_port, 2);
  run_for(300ms);
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_listener_t>(*router), 2);
  ASSERT_FALSE(a->unannounced);
  ASSERT_FALSE(a->retention_armed);
  ASSERT_TRUE(find_listener(*router, "b") == b);
  ASSERT_EQUAL(b->discovered_endpoints(), size_t(1)); // its interface 3 one
  ASSERT_EQUAL(one.peers.size(), size_t(1));
  forget_peers(handler, *router);
}

// Rig, AC25 (2026-12-04): avahi renames a live service while another host
// takes its old name; heard in the order "the old name moved to the other
// host" (N3 replaces the endpoint, the session stays), then "the new name at
// the endpoint of the session": the listener of that session takes the new
// name, no second session.
void a_rename_heard_after_the_old_name_moved_keeps_one_session() {
  auto aseq = open_aseq("rtpm-test-n6-moved-first");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;
  rtpmidid::rtpserver_t one("one", "0");
  rtpmidid::rtpserver_t two("two", "0");
  const auto one_port = std::to_string(one.port());
  const auto two_port = std::to_string(two.port());

  auto *listener = up_listener(*router, "svc", one, 1000ms);
  ASSERT_TRUE(listener != nullptr);
  mdns.discover_event("svc", "127.0.0.1", two_port, 2);
  ASSERT_TRUE(listener->session_at("127.0.0.1", one_port)); // N3 kept it
  mdns.discover_event("svc #1", "127.0.0.1", one_port, 2);
  run_for(300ms);
  // the session's listener takes the new name; the host that took "svc" is
  // another export and gets a listener of its own (change review, 12-04)
  ASSERT_EQUAL(count_peers<rtpmididns::local_alsa_listener_t>(*router), 2);
  ASSERT_TRUE(find_listener(*router, "svc #1") == listener);
  ASSERT_TRUE(listener->has_discovered("127.0.0.1", one_port, 2));
  ASSERT_FALSE(listener->has_discovered_anywhere("127.0.0.1", two_port));
  auto *other = find_listener(*router, "svc");
  ASSERT_TRUE(other != nullptr && other != listener);
  ASSERT_TRUE(other->has_discovered("127.0.0.1", two_port, 2));
  ASSERT_EQUAL(one.peers.size(), size_t(1));
  ASSERT_TRUE(listener->session_up());
  forget_peers(handler, *router);
}

// Retention is disarmed when the session comes back (a restarted server on
// the same port), and armed when the listener's port loses its last
// subscriber while unannounced (R6).
void retention_ends_with_a_session_and_starts_with_no_subscriber() {
  auto aseq = open_aseq("rtpm-test-n6-retention-2");
  if (!aseq)
    return;
  discovery_without_avahi();
  auto router = std::make_shared<rtpmididns::midirouter_t>();
  rtpmididns::rtpmidi_remote_handler_t handler(router, aseq);
  auto &mdns = *rtpmididns::mdns;
  short_retention_t retention(800ms);

  auto server = std::make_unique<rtpmidid::rtpserver_t>("server", "0");
  const auto port = std::to_string(server->port());
  auto *listener = up_listener(*router, "svc", *server, 100ms);
  ASSERT_TRUE(listener != nullptr);
  kill_without_goodbye(server);
  rtpmidid::rtpserver_t restarted("server", port);
  mdns.remove_event("svc", "127.0.0.1", port, 2); // lost, then a new session
  run_for(1600ms);
  ASSERT_TRUE(find_listener(*router, "svc") == listener);
  ASSERT_TRUE(listener->session_up());
  ASSERT_FALSE(listener->retention_armed);

  listener->disconnect_from_remote_server(); // its last subscriber went
  run_for(100ms);
  ASSERT_TRUE(find_listener(*router, "svc") == listener);
  ASSERT_TRUE(listener->retention_armed);
  run_for(1000ms);
  ASSERT_TRUE(find_listener(*router, "svc") == nullptr);
  ASSERT_EQUAL(handler.peers.size(), size_t(0));
  forget_peers(handler, *router);
}

int main(int argc, char **argv) {
  test_case_t testcase{
      TEST(create_port_reports_a_failure_as_a_negative_number),
      TEST(a_discovered_peer_without_a_port_gets_no_listener),
      TEST(a_port_that_cannot_be_made_gives_the_control_socket_an_error),
      TEST(the_start_up_ports_fail_the_start),
      TEST(a_session_without_a_port_is_refused_after_its_event),
      TEST(a_second_connected_makes_no_port),
      TEST(a_moved_service_keeps_one_endpoint_per_interface),
      TEST(a_live_client_is_handed_the_new_endpoint),
      TEST(a_remove_with_a_session_up_keeps_it),
      TEST(an_unannounced_listener_goes_with_its_peers_goodbye),
      TEST(a_listener_given_by_hand_outlives_a_remove),
      TEST(a_remove_checks_the_session_and_a_restarted_server_gets_a_new_one),
      TEST(an_announce_again_checks_the_session),
      TEST(a_remove_on_one_interface_leaves_the_same_address_on_another),
      TEST(a_renamed_service_keeps_its_listener_and_session),
      TEST(a_rename_heard_first_keeps_one_listener),
      TEST(a_name_is_not_moved_onto_an_endpoint_another_listener_serves),
      TEST(an_unannounced_listener_with_no_session_goes_after_its_retention),
      TEST(a_rename_across_two_interfaces_keeps_one_listener),
      TEST(a_listener_given_by_hand_follows_a_rename),
      TEST(a_new_name_heard_before_the_old_ones_remove_is_kept),
      TEST(an_endpoint_announced_under_a_busy_name_is_announced),
      TEST(a_rename_heard_after_the_old_name_moved_keeps_one_session),
      TEST(retention_ends_with_a_session_and_starts_with_no_subscriber),
  };

  testcase.run(argc, argv);
  rtpmididns::mdns = nullptr;
  return testcase.exit_code();
}
