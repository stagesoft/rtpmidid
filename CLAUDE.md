<!-- SPDX-FileContributor: Ion Reguera <ion@stagelab.coop> -->

# rtpmidid

Part of the **CUEMS** ecosystem — see the [`cuems-RELATIONS`](https://github.com/stagesoft/cuems-RELATIONS) repo for the system index, architecture diagram, and protocol/port map.

## Role

Stagesoft's RTP-MIDI (AppleMIDI) daemon (fork). Bridges ALSA MIDI ↔ network RTP-MIDI and **distributes MTC across the cluster** so every node's `Midi Through Port-0` sees the controller's timecode. Peers are discovered via avahi `_apple-midi._udp.local`; timecode rides UDP :5004. C++. Service `rtpmidid.service`, `PartOf=cuems-node.target` via a cuems drop-in. Prebuilt `.deb` cached at `rc1_packages/rtpmidid_*.deb`.

## Role-aware config

cuems-common ships `/usr/share/cuems/rtpmidid/default.ini.{controller,node}` and a helper `cuems-write-rtpmidid-config` (rtpmidid's `ExecStartPre`) that picks the template by presence of `/etc/cuems/master.ip` and writes the runtime INI to `/run/cuems/rtpmidid.ini`. The cuems drop-in overrides ExecStart to `--ini=/run/cuems/rtpmidid.ini`, leaving the upstream conffile `/etc/rtpmidid/default.ini` untouched. The node template declares `[connect_to] hostname=controller.local name=controller`, so the controller's relay port appears in every node's ALSA seq as a port named `controller`.

Because the config is generated only at ExecStartPre, a **role flip requires restarting rtpmidid** (see the cuems-common role-flip procedure).

## Field notes / gotchas

- **Cold-boot avahi race (FIXED).** rtpmidid can start ~170ms *before* `avahi-daemon.service`; its avahi-client isn't connected yet so it defers registration ("No group to announce to...") and — pre-fix — **never made good on the deferred announce** when avahi later connected. Result: the controller published ZERO `_apple-midi._udp` services, so nodes couldn't discover the MTC-bearing auto-export and got no MTC (sessions look "up" but carry no MIDI; asymmetric — controller sees nodes, nodes don't see controller). Fix: `lib/mdns_rtpmidi.cpp` `client_callback()` now calls `announce_all()` on `AVAHI_CLIENT_S_RUNNING` (this is the one that actually fixes it), plus a cuems-common drop-in `rtpmidid.service.d/cuems-node-group.conf` with `Wants/After=avahi-daemon.service` (belt — do NOT add `network-online.target`, it creates an ordering cycle that deletes rtpmidid's start job). Shipped as **rtpmidid 26.06~1stagelab1** + cuems-common. Recovery on an affected running box: `systemctl restart rtpmidid` (controller-local players are unaffected — they read MTC from MtcMaster via ALSA). Red herrings ruled out: kernel multicast routes (avahi owns egress), `rtpmidid-cli router.connect` (export ignores router `send_to`).
- **Avahi hostname collision on cloned nodes → no MTC.** `/etc/avahi/avahi-daemon.conf` sets `host-name=<derived-from-clone-source>` (often the source's MAC). On a freshly imaged clone both hosts claim the same name → avahi auto-suffixes the second to `<name>-2` and `<name>.local` then resolves ambiguously. rtpmidid uses the *advertised* hostname from mDNS, so peering fails (`Error getting address info for <MAC>.local:5004`) even though `controller.local` resolves. Fix: set a UNIQUE `host-name=` per host (match `role_id`), then restart avahi-daemon + rtpmidid. **Note:** the MTC actually rides the controller's `Midi Through-Midi Through Port-0` `_apple-midi` export, NOT the `controller` (5004) control session — verify both connect (`Latency Midi Through-...`). Also: restarting avahi-daemon on the controller cascades a cuems-controller-engine restart (binds to avahi) → unloads the running project — treat as project-disrupting. Verify end-to-end on a node: `timeout 4 aseqdump -p 14:0 | grep -c quarter` (~100/s = MTC arriving).
- **Never run `rtpmidid-cli` on a node during a show (T7-15, measured 2026-10-23, test2 node01, 26.06~1stagelab3).** `rtpmidid-cli status` stalls rtpmidid's event loop past the CK (clock-sync) timeout: the node's session drops and the node gets **no MTC for ~37 s** (a second 5 s gap ~40 s later) until the controller's export reconnects. The first quarter frames after the reconnect can be **stale**, so a following player jumps to the wrong place once and then resyncs (~0.2 s of wrong audio). Present in every deployed rtpmidid, not a regression. The fix belongs in the control-socket handling (a query must not block the data path) and is a separate backlog task; it is deliberately kept out of the T7-16 session-policy fix (a CK timeout tearing the session down at once, 30 s retry) to keep that change's blast radius small. Detail: `cuems-RELATIONS/baselines/1amfwm7e6cw-varispeed-probe/step7/README.md` (T7-15, T7-16).

## Session recovery (1amfwm7fgu7, from 26.06~1stagelab4)

Up to 26.06~1stagelab3, a lost session did not always come back by itself (T7-16: a CK timeout tore it down and the next
try waited 30 s), and the server leaked an ALSA port per repeated invitation (1amfwm7h80b). From
the release that carries this branch the rules are as follows. Spec and decisions: `cuems-RELATIONS/Plans/2026-11-25-rtpmidid-session-recovery-1amfwm7fgu7.md`
(C1–C8 client, V1–V6 server, N1–N5 discovery, M1–M4 ports).

- **Client** (`lib/rtpclient.cpp`): everything runs on a 1 s tick. One invitation or clock-sync (CK0) try per tick, never
  a 30 s pause. Every attempt draws a new token and a new random 32-bit SSRC. Clock sync is judged in tries (10), each
  armed when the one before it is sent, so a stalled event loop costs one try, not the session. MIDI from the server in
  the last 10 s postpones the verdict (only the replies are being lost). A repeated or foreign OK, a late CK1 and a BY
  with another token change nothing. An endpoint replaced while its attempt runs is dropped at the next tick.
  `check_session()` is one CK try judged by an on-time tick.
- **Server** (`lib/rtpserver.cpp`, `lib/rtpserverpeer.cpp`): a session is (address, base port, SSRC). A new control
  invitation from a known client (same address and SSRC, other port or token) replaces its older sessions and their ALSA
  ports. No clock sync for 60 s expires a session; a session still incomplete (e.g. MIDI only) 5 s after it was made is
  removed even if it answers clock sync. Both binds are checked.
- **Discovery** (`lib/mdns_rtpmidi.cpp`, `src/`): a discovered peer is the IPv4 address avahi resolved, one endpoint per
  interface, replaced when the service moves; resolvers live as long as the service. **N4:** an avahi REMOVE does not end
  a session that is up (the record can expire while the network is away): the listener is kept, *unannounced*, and goes
  with its peer's goodbye. **N5:** when a kept service is removed or announced again its session is checked at once: a
  live server answers in milliseconds; a restarted one (a restart sends no goodbye) loses the session in about 1 s and
  the client reconnects to the new process. A peer also listed in `[connect_to]` is never removed by discovery.
  **N6 (Spec rev 8):** one discovered endpoint (address, port, interface) is served by one listener. avahi renames a
  service whose name another host also announces (`X` → `X #1`): the listener that serves the endpoint takes the new
  name and keeps its session, whatever the order of REMOVE and NEW (its ALSA port keeps the name it was made with; a
  `[connect_to]` listener keeps its configured name). A listener serves the endpoint of its live session too, even after
  its name moved to another host (`X` taken elsewhere before `X #1` is heard): it takes the new name there, and its
  endpoints at the other host get a listener of their own under the old name. A name announced at an endpoint another
  listener serves is not moved onto it. An unannounced listener with no session goes after **30 min** unless the session or its service
  comes back. Before this (test2, 2026-12-04) a rename gave two sessions to one export: every MTC quarter frame twice.

**Journal lines** (grep these on a node or the controller):

```
Session lost: <peer>, reason: clock sync unanswered after <n> tries   (or: … after its service changed)
Still no session: <peer>, <n> invitations in <s> s, last error: …     (once a minute while absent)
Session restored: <peer> after <s> s
Session replaced: … by a new invitation from port <p>                 (server)
Session expired: …, no clock sync for 60 s                             (server)
Incomplete session removed after 5 s: …                                (server)
Service no longer announced: <name>; session kept at <addr>:<port>
Service announced again: <name> (<addr>:<port> on interface <i>)
Service renamed: "<old>" -> "<new>" (…); its listener, session and ALSA port (still named "<old>") kept
Service "<name>" now at <addr>:<port> on interface <i>, which "<other>" already serves: not served twice; …
Service "<old>" at <addr>:<port> on interface <i> is another export than the session of "<new>" at …: it gets a listener of its own
No session with <name>, which is not announced: it goes in 1800 s unless the session or its service comes back
Remove remote peer <name> / midipeer <n>: not announced and no session for its retention time   (or: … and it said goodbye)
```

**Measured** on test2 (controller + node01, real MTC, test builds `.3`/`.4`, 2026-11-30/12-01) and test3: MTC back 0.07–0.31 s after a
30 s network drop (stock: 30–62 s of silence); a 60 s link loss 66.7 s of silence (103.5 s before); a controller restart
2.0 s, as stock (1.9 s; 28.5 s on an intermediate build without N5);
node restart, kill and avahi restart no silence; the controller's ALSA ports unchanged across 21 drops overnight and a 2 h
idle (test3). Mixed versions work both ways; an old controller keeps its own port leak until upgraded. Evidence:
`cuems-RELATIONS/baselines/1amfwm7fgu7-session-recovery/README.md`.

**Two client hosts** against one server are proven on test2 with a second node (AC19, 2026-12-04: a 30 s drop, both
back 0.008 s after it; one node away 10 min, the other with no gap). **Not proven on a rig:** one service seen on two
real interfaces of a client (unit tests and a spike only; no test box has two interfaces to its controller, AC23).

**Known limits:**
- An *unannounced* listener whose port loses its last subscriber, or whose peer's MIDI-port goodbye is lost, keeps one
  idle ALSA port until its service is announced again (R6/R7), at most 30 min since N6.
- An old client with one SSRC for life whose MIDI invitation overtakes its control one keeps its older sessions until
  they expire (60 s) (R8).
- A restart loop can still hit systemd's start limits on `cuems-midiconnector`.
- T7-15 above is **not** fixed by this work: `rtpmidid-cli status` still stalls the loop. A stall now costs one CK try,
  and a lost session is retried at the next tick, but the T7-15 case itself has not been re-measured.

**Tests:** `tests/test_session_recovery.cpp` (client and server) and `tests/test_daemon_recovery.cpp` (daemon and
discovery). Most daemon tests need the ALSA sequencer: run them as a user in group `audio`, otherwise they skip **and
report OK**. Test suites are not run on casas (on test2/test3, as `stagelab`). `test_midirouter2` fails on
`pre_release_1` from before this work.

## Building a release

The Stagelab line is **`pre_release_1`**; a release is a `debian/changelog` entry committed on it (items name their task
id). Build in a checkout or worktree of that commit with `debuild -us -uc -b -d` (stagelab3's log:
`dpkg-buildpackage -us -uc -ui -b -d`, then lintian); the `.deb`s land in the parent directory: `rtpmidid_*.deb` and
`librtpmidid0_*.deb`. `librtpmidid0` keeps soname 0 and has no stable ABI: nothing outside this repository links it, so
both packages always go out together. Two traps:
- the workspace `make rtpmidid` builds a worktree of **`debian/bookworm`** whenever the checkout is on another branch, and
  that branch is upstream 24.12 with no Stagelab patch;
- the repository's own `make deb` runs `debian/update-changelog.py`, which **overwrites the top version** with
  `git describe`.

The upstream README (`README.md`, `README.librtpmidid.md`) documents general rtpmidid/librtpmidi usage.
