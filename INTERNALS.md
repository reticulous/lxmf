# lxmf — internals

Maintainer reference for the `lxmf` task: the wire codec, the ITS framing,
the storage schema, the identity model, and interop. The [README](README.md)
is the operator guide. This document is self-authoritative.

`lxmf.cpp/.h` runs as one FreeRTOS task and has **zero microReticulum (mR)
includes**. LXMF is a layer *above* the Reticulum stack, implemented from
scratch against the **`markqvist/LXMF` Python reference, pinned to LXMF
0.9.8**; mR is rnsd's concern, reached only through rnsd's byte-array C API
(`rnsd.h`: sha256, sign, verify, destination-hash, identity
generate/erase/recall, request-path). So "upstream" below means upstream
**LXMF**, not mR.

---

## 1. Everything this straddle adds (vs upstream LXMF)

Upstream couples an `LXMRouter` co-process with a UI and a private store.
Our realisation keeps the wire format byte-compatible but replaces the
architecture and resolves several behaviours the storage model forces.

1. **No `LXMRouter` — a firmware task + the storage SoT.** The inbox is
   `message_id → wire + sidecar fields`; every message is re-verifiable from
   its bytes alone, and every frontend is coherent with zero merge logic.
   This is the headline divergence (and why a port was rejected).
2. **Native in-tree msgpack codec.** LXMF needs only
   fixarray/fixmap/str/bin/uint/int/float/nil, so `lxmf.cpp` inlines its own
   writer (`mpPack*`) and walker (`mpScan`/`mpScanNext`) — no allocator
   dependency, no Arduino MsgPack. The walker bails on `fixext`/`ext` (LXMF
   uses none); the decoder tolerates `float32/64` timestamps from the Python
   reference (`f*1000 → uint64` ms) though we always pack `uint64`.
   Implemented in `lxmPackPayload`, `lxmPackWire`, `lxmParsePayload`,
   `lxmMessageIdHex`.
3. **Method auto-selection in firmware.** Upstream makes the caller pick the
   mode; we resolve per-message → per-identity default → `auto` and
   auto-promote oversize (or an already-open conversation Link) to DIRECT/Resource
   (§6), because the storage API has no good place for a human to pick
   transport per send.
4. **Opportunistic 16-byte strip lives in rnsd, not lxmf.** On the wire,
   OPPORTUNISTIC drops the leading dest hash; lxmf always hands rnsd the
   **full** wire (`dest||src||sig||packed`), and rnsd does the strip on
   `OUT_PACKET` and the prepend on `IN_PACKET`. **DIRECT does not
   strip/prepend** — a Link packet carries the full wire, so lxmf passes the
   Link payload verbatim both ways (prepending on the Link path doubles the
   dest and the signature fails).
5. **Resource hand-off is a shared-memory aux, not in-band.** Large messages
   go via `rnsdLinkSendResource` + the `RNSD_LINK_RESOURCE_AUX_PORT (101)`
   completion aux, keeping the data path type-byte-free. The port is rnsd's
   and every link consumer opens the same number — rnsd reports the Resource
   lifecycle there by task handle, so it carries no consumer's name.
6. **`OUT_RESULT status=0 ≡ sent`, never `delivered`.** An opportunistic
   packet ends as `delivered` only on rnsd's second result for the same
   `send_id`, carrying the recipient's packet proof; a DIRECT/Resource
   transfer finishes on the Link proof. `applyOutResult` must not
   optimistically upgrade on the first result.
7. **Unknown-sender inbound is buffered, then replayed.** When
   `rnsdRecallPubkey` misses (we've never heard the sender announce), the raw
   wire is parked in a per-identity `pending_verify` queue
   (`LXMF_MAX_PENDING_VERIFY = 25`, `LXMF_PENDING_VERIFY_TTL_MS = 30 min`,
   oldest evicted at the cap) and a path request is issued. Once the sender
   becomes recallable — via their announce (`drainPendingVerify` from the
   announce-fanout) or any path-request response (the 1 Hz
   `drainAllPendingVerify` backstop) — the buffered wire replays through
   `onInboundLxm` and verifies. Opportunistic LXMF has no retransmission, so
   buffering is what keeps a single-packet message from a not-yet-known sender
   from being lost.
8. **Per-contact message store.** `msgs.<peer>.<key>` rather than a flat
   `msgs.<key>` pile; `cmd.{send,cancel,delete}` value is `<peer>/<key>`
   (`delete` also takes a bare `<peer>` = whole conversation; `prune` is
   `<peer>/<age seconds>` and fans out into single-message deletes). The `<peer>`
   subtree is the seam any future retention/eviction hangs on; this layout
   itself adds no eviction.
9. **Proof-of-work stamps** (`lxmf_stamp.cpp`) — generate and validate,
   self-contained SHA-256/HMAC/HKDF kept off the shared HW SHA engine (§8).
10. **Notification sound** — inbound delivery plays `s.lxmf.sound` through
    the optional spangap/audio engine, every call site gated on
    `CONFIG_STRADDLE_AUDIO && CONFIG_AUDIO_OUT_ENABLE` (the engine is staged
    on boards without a speaker too; only a board with one turns output on).
11. **The proxy client** (§8c). An account can live on an always-on device
    instead of this one: the server holds the same keys, registers and
    announces the same `lxmf.delivery`, and this end holds a permanently-open
    Channel to it. Upstream has nothing like it — its answer to the same
    problem is the propagation node, which needs every other client to change.
    This needs nothing of anyone, and pays for it by putting the account key and
    the full cleartext on two devices instead of one.
12. **Groups** (§8d). A group is an identity slot that re-sends what its
    members send it. Upstream reserves `FIELD_GROUP` and defines nothing for
    it; this gives it a shape and needs nothing of a member's client.
13. **Disappearing messages** (`FIELD_SELF_DESTRUCT = 0x100`, README
    "Disappearing messages"). A per-conversation timer, announced to the peer
    by an empty message carrying it and then carried by every message. The
    firmware decides what an inbound value means (`sdHear`: a change, or a
    client without the feature), the frontends stamp `opened_ts` when they
    first draw a message and skip what has run out, and `cmd.expire` deletes it
    — one key per conversation, since a per-message `cmd.delete` loop would
    overwrite its own self-clearing key.

### Not present (upstream features deliberately unbuilt)

State these as absent, not "coming":

- **Tickets** (the contact-exemption shortcut). `FIELD_TICKET = 0x0C` is
  parsed on inbound and logged, but never stored, used, or issued (upstream's
  value shape is `[expiry_unix_s, ticket_16B]`, with 21 d expiry / 14 d renew
  / 5 d grace lifetimes). No stamp is ever skipped — every stamped send pays
  full PoW. `s.lxmf.auto_ticket` is read by nothing.
- **Running as a propagation node** — no store-and-forward hosting, no
  `lxmf.propagation` IN destination, no `/get`/`/offer` handlers, no
  node-to-node sync/peering (peering stamps use a 25-round workblock).
  The *client* side of PROPAGATED (`0x03`) — upload to a node and sync
  from a node — IS implemented; see §8b.
- **PAPER mode** (`0x05`).
- **Audio messages** (`FIELD_AUDIO = 0x07`; such messages display
  "[audio — unsupported]"), and **externalised blob attachments**.
- **Per-attempt give-up.** There is no `MAX_DELIVERY_ATTEMPTS`; the delivery
  queue (§6) bounds a message by wall clock (`s.lxmf.delivery_timeout`), not
  by a count, and a message that timed out is re-issued by the client writing
  `cmd.send` again.
- **Multi-identity UX.** The schema is an array from day one
  (`LXMF_MAX_IDENTITIES = 10`); single-identity simply runs at `n = 0`. There
  is no picker / generate / import flow beyond the settings panes.
- **Several proxy clients on one account.** That is read state, deletion
  propagation and per-client cursors — actual IMAP, and a different shape from
  §8c. It is not an increment: do not half-build toward it.

---

## 2. The lxmf task

One FreeRTOS task, **core 1, prio 1, 8 KB PSRAM stack**, single wait point
`itsPoll(deadline())`. There is no DataChannel and no `LXMF_PORT_*` for
consumers. Every frontend reads/writes storage; lxmf subscribes to its own
command subtree and reacts. The control surface collapses to "writes to
storage drive every state change"; the only thing not expressible by
subscription — "do X now, no persistent state" — uses the self-clearing-key
convention (§3).

```cpp
itsServerInit(); open LXMF_LINK_INBOX_PORT (100) + RNSD_LINK_RESOURCE_AUX_PORT (101)
itsClientInit(24);                                 // dests, both announce subs,
                                                   // conv links, proxy Channels
storageSubscribeChanges("lxmf.cmd.",        onIdentityLevelCmd);
storageSubscribeChanges("lxmf.url_web",     onOpenContactUrl);
storageSubscribeChanges("lxmf.url_lcd",     onOpenContactUrl);
loadAllIdentities();                               // load/create slots + per-id cmd subs
queueScanStorage();                                // in-progress outbounds back on the delivery queue
for n used: connectOurDest();                      // …unless proxy_role == client (§8c)
connectAnnounceSub();                              // RNSD_PORT_ANNOUNCES, "lxmf.delivery"
connectProxyAnnounceSub();                         //   "     "     "    , "lxmproxy.server"
for (;;) {
  itsPoll(nextDeadline());                         // ITS callbacks OR 1 Hz deadline
  if (1 s elapsed) {
    publishStats(); resolveDirectSends(); convReap();
    proxyClientTick();                             // the proxy Channel + its handshakes (§8c)
    applyAcceptGates();                            // lxmf.id.<n>.accept → rnsdDestSetAccept
    queueSweep() when its interval has come round (§6);
    reconnect dropped our-dests / announce subs;
    drainAllPendingVerify (replay buffered inbound on now-known senders);
    the one-shot startup announce, when its arming tick has come round
  }
}
```

It waits on `rns.ready` (bounded ~120 s) before starting, and `waitForTime`
before connecting, so the first announce is never 1970-stamped. That announce
is armed ~30 s out from bring-up and is the only one this task schedules:
setting the stored announce is all lxmf does, and airing it belongs to each
interface (§9). An interface that registers later needs nothing from here —
rnsd replays the stored announce onto it, pinned.

Callbacks (mailbox recv, announce-sub recv, cmd handlers, resource aux) run
inline from `itsPoll` dispatch on the lxmf task — there is no event-pending
flag and no scan walker.

## 3. Storage-as-API and the subscription surface

**Single writer per subkey.** Client-owned and firmware-owned fields are
strictly disjoint, so the firmware's subscriptions match exactly what
clients write — no self-notify churn.

| Field | Owner | Notes |
|---|---|---|
| `msgs.<peer>.<key>.{peer,title,content,thread,method}` | client | editable while `stage==draft` |
| `msgs.<peer>.<key>.read` | client | inbound flag; firmware ignores it |
| `msgs.<peer>.<key>.stage` | client writes initial `draft`; firmware owns all later values | transitions only via `cmd.*` |
| `msgs.<peer>.<key>.{wire,message_id,attempts,last_error}` | firmware | derived after pack |
| `contacts.<m>.*` | client, except: firmware stubs on first inbound/outbound, refreshes `display_name` on every announce and `last_seen` on every inbound | `nick`/`trust` are purely client-owned |
| `lxmf.cmd.*`, `lxmf.id.<n>.cmd.*` | client writes, firmware deletes | imperative actions |

**Self-clearing command keys.** One-shot actions with no persistent state;
existence = request, absence = ack. The firmware-side subscription surface
is deliberately narrow:

| Subscription | Installed | Fires for | Handler |
|---|---|---|---|
| `lxmf.cmd.` | once in `lxmfTaskMain` | `identity_new` / `identity_import` / `identity_destroy` / `group_new` / `group_delete` / `pn_sync` / `pn_add` | `onIdentityLevelCmd` |
| `lxmf.id.<n>.cmd.` | per slot, by `createIdentityForSlot`/`loadIdentityForSlot`; removed by `destroyIdentity` | `send` / `cancel` / `delete` / `prune` / `announce` / `group_leave` / `group_info` / `group_members` and the rest of the per-identity verbs; on a group's slot `member_add` / `member_del` / `members_set` / `members_init` | static `onIdCmd<n>` → `handleIdCmd(n,…)` |
| `s.lxmf.identity_pending` | once in `lxmfTaskMain`, which first runs any value already stored | a display name persisted by the LCD onboarding wizard, which runs before lxmf starts | `onIdentityPending` (runs `identity_new`, then unsets the key) |
| `lxmf.url_web`, `lxmf.url_lcd` | once | a tapped `lxmf@<hash>` link | `onOpenContactUrl` (path request only) |
| `s.lxmf.debug.only_local` | once | live debug-verbosity toggle | inline lambda |

The slot index is captured at compile time in one static stub per slot
(`onIdCmd<N>`) so the callback stays `(key,val)` with no key parsing. **The
firmware never subscribes to `s.lxmf.*` or `lxmf.id.<n>.*` (non-`cmd`).**
Every firmware write to message records or ephemeral mirrors is silent
relative to its own subscriptions — the cmd command keys are the only wake
sources. Resist widening these prefixes "for symmetry."

`onOpenContactUrl` does **not** consume its key: the value is
`<hash>[:<nonce>]` and the nonce already makes a repeat tap a fresh change.
Unsetting it raced the browser sync (set+unset coalesced in one flush and
the SPA mirror never saw the hash), so it is left in place.

## 4. Wire format

`LXMessage.pack()`:

```
destination_hash(16) | source_hash(16) | Ed25519 sig(64) | msgpack(payload)
```

- `LXMF_OVERHEAD = 112` B; the destination hash is **16 bytes**.
- Payload msgpack tuple order is **`[timestamp, title, content, fields]`** —
  **title before content.** (The upstream README says content-then-title;
  the code is authoritative. Getting this wrong = zero interop.)
- Signature scope is **`dest || src || packed || SHA-256(dest || src ||
  packed)`** — the SHA-256 of the data is signed *in addition to* the data.
  Signing only the data does not interop.
- `message_id = SHA-256(dest || src || packed)` — never on the wire; both
  sides re-derive it.
- `src` is the sender's **`lxmf.delivery` destination hash**, not the
  identity hash. The recipient does `Identity.recall(src_hash)`, and that map
  is keyed by destination hash; a wrong `src` is a silent drop.
- `transient_id = SHA-256(lxmf_data)` is the propagation store's index,
  where `lxmf_data = dest16 || destination-encrypted(src+sig+payload)` and
  the hash is taken **before** the propagation stamp is appended —
  **`transient_id ≠ message_id`** (see §8b).

Constants: `LXMF_DEST_HASH_LEN = 16`, `LXMF_SIG_LEN = 64`,
`LXMF_OVERHEAD = 112`, `LXMF_OPP_PAYLOAD_MAX = 383` (RNS ENCRYPTED_MDU —
single-packet plaintext ceiling). `FIELD_REPLY_TO` is stored hex64 but packed
as raw 32 B on the wire (`lxmPackPayload` converts both ways).

### Delivery modes (`LXMessage` mode codes)

| Mode | Code | Single-packet content | Mechanics |
|---|---|---|---|
| OPPORTUNISTIC | 0x01 | payload ≤ 383 B (ENCRYPTED_MDU); ~290 B title+content after src16+sig64+msgpack | one RNS encrypted packet, ECDH AES-128 per packet, to the recipient's announced ratchet when they advertise one |
| DIRECT | 0x02 | ~319 B/pkt, larger via Resource | RNS Link — its own ephemeral exchange per link, so ratchets do not apply |
| PROPAGATED | 0x03 | — | not implemented here |
| PAPER | 0x05 | — | not implemented here |

### Field registry (`LXMF.py`, msgpack int keys)

`0x01 EMBEDDED_LXMS, 0x02/0x03 TELEMETRY[_STREAM], 0x04 ICON_APPEARANCE,
0x05 FILE_ATTACHMENTS, 0x06 IMAGE, 0x07 AUDIO, 0x08 THREAD, 0x09/0x0A
COMMANDS/RESULTS, 0x0B GROUP, 0x0C TICKET, 0x0D EVENT, 0x0E RNR_REFS, 0x0F
RENDERER, 0x30 REPLY_TO, 0x31 REPLY_QUOTE, 0x40 REACTION, 0x41 COMMENT,
0x42 CONTINUATION, 0xFB-0xFD CUSTOM_*, 0xFE NON_SPECIFIC, 0xFF DEBUG`.
`RENDERER ∈ {PLAIN, MICRON, MARKDOWN, BBCODE}`. Ours, above that range:
`0x100 SELF_DESTRUCT` (msgpack int32, seconds after first display; 0 = off).

Of those, this implementation packs and parses `REPLY_TO` (raw 32 B message
hash), `REPLY_QUOTE` (UTF-8 fragment of the quoted message),
`SELF_DESTRUCT` (always packed `0xD2` + 4 bytes; read from any int encoding,
a negative value read as 0) and `GROUP` (its shapes are in §8d),
parses and logs `TICKET`, and skips the rest without failing the parse. The quote is optional
and travels only when the user picked a fragment out of the message they are
replying to; a plain reply carries `REPLY_TO` alone and each end draws the
preview from its own copy of the quoted message. **A received quote is drawn
only where it really occurs in the message `REPLY_TO` names** — a fragment that
is not a substring of that message is dropped at display, so a sender cannot put
words in the other party's bubble, and a quote of a message this device does not
hold is not shown at all. A `REPLY_QUOTE` with no `REPLY_TO` is drawn as it came:
it is what a group sends on when it can no longer name the recipient's copy of
the message quoted (§8d), and is stored and drawn rather than dropped.
MeshChatX and Columba pack and parse both fields the same way (raw 32 B hash,
UTF-8 quote). Upstream's reference clients (Sideband, NomadNet, MeshChat)
implement neither, so a reply reaches them as an ordinary message and loses only
the quote.

### Identity & destinations

LXMF uses an `RNS.Destination.SINGLE` (Ed25519 + X25519) on aspect
`lxmf.delivery`. The identity is the standard RNS Identity — there
is no LXMF-specific keypair. lxmf only computes `Destination::hash(id,
"lxmf", "delivery")` as a static pre-computation for storage publishing;
rnsd hosts the actual IN `Destination`.

Ratchets ride on that hosting and cost lxmf nothing: rnsd rotates the
destination's ratchets, advertises the current one, and tries all retained ones
when decrypting (rns/INTERNALS §4.2). Senders that heard no ratchet still reach
us — nothing here enforces them, unlike upstream's optional
`enforce_ratchets`.

## 5. ITS framing — `RNSD_PORT_DEST` (the mailbox)

One bidirectional connection per identity (lxmf is the active connector both
directions — only it knows where its keys live). Connect payload
`rnsd_mailbox_connect_t`: `aspect = "lxmf.delivery"`, `identity_key` (a
storage path, never the key bytes — keys are passed to rnsd by reference),
`dest_type`. rnsd derives the dest hash, registers it for inbound dispatch,
hosts the `Destination`, and owns `Transport::request_path` and the
in-flight retry table.

In-band frames (first byte = opcode):

| Opcode | Dir | Payload | Handler |
|---|---|---|---|
| `0x01 OUT_PACKET` | lxmf→rnsd | `send_id(2) \| lxm_wire` | `processSend` |
| `0x02 OUT_RESULT` | rnsd→lxmf | `send_id(2) \| status(1) \| rtt_ms(4 BE) \| hops(1)` | `applyOutResult` |
| `0x03 OUT_CANCEL` | lxmf→rnsd | `send_id(2)` | `processCancel` |
| `0x04 IN_PACKET` | rnsd→lxmf | `full LXM plaintext` (`dest(16)` re-prepended by rnsd) | `onInboundLxm` |
| `0x05 OUT_STATUS` | rnsd→lxmf | `send_id(2) \| type(1) \| tail` | `applyOutStatus` |
| `0x06 ANNOUNCE` | lxmf→rnsd | `app_data` | `sendAnnounce` |

Every frame carries its payload and nothing about the radio: an inbound Link
packet forwarded by rnsd's `onLinkPacketCb` is the Link plaintext verbatim, a
concluded Resource is its bytes, and every link consumer here (inbound-Link
inbox, conversation links, the propagation upload link) parses from byte 0. The
proxy Channel (§8c) is the exception in shape but not in discipline: rnsd frames
a Channel message `[msgtype:2 BE][payload]`, so that consumer reads past the
two-byte prefix and from byte 0 of what follows. Radio measurements — a peer's signal and the
path loss in both directions — are the radio interface's business: iface-lora's
SUPE publishes them per peer as `lora.<n>.meas.<slot>.*`, and `lxmfPeerMeas`
(§6, Ping) is the one reader here.

`OUT_RESULT.status`: `0` sent (opportunistic egress acknowledged) · `1`
delivered (the recipient's packet proof arrived — rnsd sends this as a second
result for the same `send_id`, or `PROOF_TIMEOUT` instead) · `2` cancelled (after our `OUT_CANCEL`) ·
`3` evicted (rnsd resource limit) · `4` failed (no route before rnsd's path
deadline) · `5` proof timeout (no proof within `s.rnsd.proof_timeout_s`) ·
`6` too large for a single packet. Path/link/retry progress before any of
these is narrated via out-of-band `OUT_STATUS` aux frames (`REQUESTING_PATH`, `PATH_KNOWN`,
`EGRESS_QUEUED`, `LINK_ESTABLISHING`, `RESOURCE_PROGRESS`,
`RETRY{attempt,reason}`, `PATH_LOST`). LXMF owns the give-up policy. `send_id`
is a 16-bit per-identity correlator (wraps to 1, skipping 0), resolved back
to the message key via `outboundFindBySendId`. The same port serves
`rnprobe` (connect with `identity_key = ""`).

**Inbound Links and Resources.** `connectOurDest` also calls
`rnsdDestListenLinks(handle, LXMF_LINK_INBOX_PORT = 100)`; rnsd flips
`accepts_links(true)` on the `lxmf.delivery` dest and back-connects each
accepted inbound Link to that port, feeding bytes into the shared
`onInboundLxm`. Large transfers complete on
`RNSD_LINK_RESOURCE_AUX_PORT = 101` with `rnsd_link_resource_done_t`
opcodes `RNSD_LINK_RESOURCE_{INBOUND_DONE,OUTBOUND_DONE,FAILED}`
(`onResourceAux`); the inbound buffer is rnsd-owned and released via
`rnsdResourceRelease` even on the drop path. An inbound resource can
also conclude on a conversation link *we* opened (an identified peer
replying over our link instead of opening its own); the aux's
`local_dest_hash` then carries the *remote* dest — an outbound link has
no local landing dest — so `onResourceAux` falls back to recovering the
owning identity from the packed LXM's leading 16-byte destination hash
(re-validated in `onInboundLxm`).

**Link identification.** `convGet` sends `rnsdLinkIdentify(tag)` the moment
the conversation Link is dialled — rnsd holds it until the handshake
completes and runs it ahead of anything queued on the link, so the
`LINKIDENTIFY`, signed with the identity the link was opened with, lands
before the first message does. That ordering is load-bearing in two
directions. The peer needs it to address replies back over *our* Link
(which we accept) instead of paying for its own. And a peer that has
never heard our announce — anything past the interface's service radius —
cannot recall our identity at all, so it cannot validate the signature on
an LXM that arrives first: it drops the message unread and proves
nothing. Identifying only after a delivery deadlocks exactly there, the
delivery being waited for being the one the missing identity prevents.
Once per link; `directLinkSettle` re-sends it on a delivered settle if
the aux never reached rnsd.

We do **not** send over a peer's inbound Link into us. Not every LXMF
client accepts traffic on the Link it opened, so outgoing sends always
ride a conversation Link *we* opened (reusing the already-open one if present,
else opening a fresh one — `processReady` → `convGet`). Inbound Links are
strictly receive-only: rnsd forwards the peer's LXMs on them into the
shared `onInboundLxm`, and that is all they carry. Consequently the
per-peer link icon (`publishLinks`) reflects only outgoing conversation
Links — never a peer's inbound Link into us.

## 6. Outbound lifecycle

```
client: write msgs.<peer>.<localkey>.{peer,title,content,thread,method,stage=draft}
client: write lxmf.id.<n>.cmd.send = <peer>/<localkey>      ◄── commit (same txn ideal)

handleIdCmd → split val on '/' → delete command key → processSend(id,peer,localkey):
  peer arrives from the command key (it IS the record's path segment)
  validate 32-hex → 16 B dest
  pack [ts_ms, title, content, fields]  (title BEFORE content)
  optional stamp (lxmPackWire appends payload element [4] if peer advertises a cost)
  sign over dest||src||packed||SHA-256(...)
  message_id = SHA-256(dest||src||packed); persist wire + message_id; stage=queued
  allocate outbox slot (send_id); processReady decides transport:

processReady — method resolution (after the wire is packed, so oversize
  is measured on the real payload, not a content estimate):
  msgs.<id>.method → s.lxmf.id.<n>.default_method → s.lxmf.default_method
                   → "link-always"   (resolveMethod; "auto"/empty fall through,
                                      canonMethod maps legacy direct/opportunistic)
  oversize = (wire.size() - 16 > LXMF_OPP_PAYLOAD_MAX=383)   # strip dest16, vs ENCRYPTED_MDU
  "link-always"           → use a Link
  "link-if-one-exists"    → use a Link if oversize OR our own conversation Link to peer is
                            already open (a peer's inbound Link into us never counts)
  "link-if-big"           → use a Link only if oversize, else OUT_PACKET
  "opportunistic-or-fail" → fail if oversize, else OUT_PACKET on the mailbox handle
  a sweep's retry → a Link, as oversize is, except under opportunistic-or-fail
                    and, with s.lxmf.small_retry opportunistic, for a message
                    that fits one packet (OUT_PACKET again)
  large + Link    → rnsdLinkSendResource (Resource over the Link)

publishLinks (1 Hz) re-derives lxmf.id.<n>.link.<peer> = active|establishing (unset =
  down) from s_convlinks only (outgoing Links we opened), so a Link torn down for any
  reason clears the header icon next tick. cmd.link_open/cmd.link_close (value <peer>) open/close
  on demand; CLI `lxmf link open|close|status <peer>`.
```

The pack itself sits in `resolveOutboundWire`, shared with the
propagation-node upload (§8b): RAM-outbox (`g_wireOutbox`) hit on a resend —
no re-pack and no re-paid multi-second stamp — else pack, cache, and persist
the firmware-owned record fields (`message_id`, `ts`, `status=queued`) plus
the conversation-directory bump exactly once, on that first pack.

**The payload timestamp is when the message was written, not when it is
packed.** A record that already carries a `ts` is packed with it: the composer
writes one when the user presses send, and a proxy server's `handleSend`
reproduces the owner's, which may be hours old by the time this box has a path.
Only a record with no `ts` — one the firmware itself drafted — is stamped at
pack time, in whole seconds, because the record keeps seconds and a re-pack
reads them back. So the `message_id` is stable across a re-pack after a reboot,
and a proxied account's message carries the same one on both devices.

Local outbound key is `o_<unix_ms>_<rand4>` (the real `message_id` isn't
stable while a draft mutates; it's carried as a sidecar). Inbound records key
directly by `message_id`, both under the `<peer>` subtree. The outbox slot
(`outbound_t`) carries `peer` alongside `msg_key`, so
`applyOutResult`/`applyOutStatus`/`resolveDirectSends`/`onResourceAux`
rebuild the path from a `send_id` without re-reading storage. The outbox is
8 deep; a send with no free slot waits in the delivery queue.

### The delivery queue

```
cmd.send ──► processReady (attempt) ──ok──► outbox slot ──► DELIVERED
                 │  can't yet                    │ attempt failed  │
                 ▼                               ▼                 │
             s_queue ◄───────────────────────────┘                 │
                 │  every s.lxmf.delivery_interval min (default 10),│
                 │  or at once for this peer on a delivery ◄────────┘
                 ▼
            queueSweep: queued ≥ s.lxmf.delivery_timeout min (default 60)
                        → DELIVERY_TIMEOUT, else ONE Link attempt per
                          conversation (processReady, retry = true)

            queueResendDue (1 Hz): an unproven opportunistic packet, the same
                        wire again, twice, before its conversation is swept
```

Every outbound that could not be delivered *yet* waits in `s_queue`
(`queued_t`: slot, peer, key, and the monotonic second it was first queued)
holding nothing — no outbox slot, nothing rnsd-side. `queueSweep` runs from the
1 Hz tick when `s_queueNextSweep_s` has come round, only while the queue is
non-empty, on this task: every piece of outbound state is task-local and
lock-free, and a task of its own would need locking on all of it for no gain.
Per entry: a status outside the in-progress set or `tries == 255` means it
finished elsewhere and is dropped; an outbox slot holding it means an attempt is
in flight and it is skipped; past the timeout it fails `DELIVERY_TIMEOUT`
through `msgFail` — or `RADIO_BUSY`, when the summed LoRa contention-drop
counter grew while the message sat there (`radioBusyOr` against the baseline
`queueAdd` stamped): the own transmitter never got it out, which is a different
fault from a silent recipient. Else `processReady` makes one more attempt.
`msgSetStatus` (DELIVERED / CANCELLED) and `msgFail` remove the entry, so a
message leaves the queue the moment it finishes.

**A sweep's unit is the conversation, not the message.** `processReady`'s
`retry` argument forces the Link (same exemption as oversize:
`opportunistic-or-fail` is an explicit instruction not to open one), and a Link
belongs to the pair, not to one message — so the sweep attempts each
`(identity, peer)` once and pushes the rest of that conversation's mail back
untouched, oldest first. Two things follow. The airtime of a retry is one Link
open regardless of how many messages are waiting, and no body goes out until
the peer has answered — a per-message sweep would re-send every whole message
each interval to re-learn the one fact a Link establishes once. And `tries`
stays honest: only the message actually attempted has one counted against it.

**An unproven opportunistic packet is re-sent before it is swept.**

```
rnsd → lxmf   OUT_RESULT PROOF_TIMEOUT (or the backstop)   oppProofMissed
lxmf          queueRequeue RETRYING_DELIVERY; resend_at_s = sent_s + spacing
lxmf → rnsd   OUT_PACKET, the same wire                    queueResendDue, 1 Hz
  … twice (LXMF_OPP_RESENDS), then queueKickConversation → the sweep's Link
```

`oppProofMissed` is the one place both proof-timeout paths land. While fewer
than `LXMF_OPP_RESENDS` (2) re-sends have been made — or always, for
`opportunistic-or-fail` — it stamps the queue entry's `resend_at_s` at the
opportunistic send's `sent_s` (the SENT result) plus `oppResendSpacingS`, the
larger of `s.rnsd.proof_timeout_s` and `rnsdPathBudgetS`; otherwise it kicks
the conversation as a delivered message does. `queueResendDue` runs on the 1 Hz
tick, counts the re-send on the entry (`resends`), logs it at info with the
`message_id` and attempt number, and calls `processReady` with `retry` false,
so the method resolves as it did the first time and the cached wire goes out
again unchanged. The sweep leaves an entry with a re-send scheduled alone and
lets it hold its conversation's turn. The counters live on the queue entry and
not in storage: after a reboot the rebuilt queue has none, and the first sweep
makes its Link attempt. The wire is identical across a reboot as well — the
timestamp is stamped once in whole seconds (`resolveOutboundWire`) and read
back from the record — so the recipient's `message_id` dedup holds whichever
copy arrives.

**A delivery pulls the next message through.** Draining seven messages at one
per interval would be its own defect, so `msgSetStatus` calls
`queueKickConversation` on every DELIVERED: if the queue still holds anything
for that peer, `s_queueNextSweep_s` moves to now and the next message goes on
the following 1 Hz pass — over the Link that is still open,
which is the whole reason not to wait. It is the one choke point every final status
path funnels through, so it is stated once rather than at each of them. The
sweep clears `s_queueKicked` on entry and honours it on exit: a delivery that
finishes *inline* (a peer that is another identity on this box) must not have
its follow-up pushed back out to a whole interval by the tail that arms the
next ordinary sweep.

What returns a message to the queue (`queueRequeue`: status, `tries++`,
`queueAdd`), and with which status:

| outcome | requeued as |
|---|---|
| no free outbox slot; the conversation Link is busy with an earlier send; rnsd answered `QUEUE_FULL` | `QUEUED` |
| rnsd still searching for a path after the path grace (`LXMF_PATH_GRACE_S`, 60 s, or rnsd's path budget `rnsdPathBudgetS` if longer); rnsd gave up its search (`FAILED`) | `REQUESTING_PATH` |
| opportunistic proof timeout (rnsd's second `OUT_RESULT`, or the local backstop) — a re-send of the same packet is scheduled first (above); the mailbox connection refused the frame | `RETRYING_DELIVERY` |
| Link failed to establish, closed before the send, died or timed out; no proof on a Link packet; a Resource transfer failed; no Link to be had; the Link refused the frame | `RETRYING_LINK` |

The path grace is what keeps rnsd's four-slot per-connection path table from
filling: `applyOutStatus` stamps `outbound_t.path_deadline_s` on
`REQUESTING_PATH` (cleared on `PATH_KNOWN`), and `resolveDirectSends` cancels
the send rnsd-side (`sendCancel`; the `CANCELLED` result meets a freed send_id
and no-ops) and requeues when it passes. Nothing drops a cached path. A proof
timeout resends the identical wire from `g_wireOutbox` — same `message_id`, the
recipient dedups — so a proof that was merely lost costs nothing. Local errors another
attempt cannot fix — pack/sign, malformed peer, disabled identity, mailbox not
up, body too large for the method, resource malloc/hand-off refused — fail at
once.

`cmd.send` is a fresh delivery: `processSend` removes any queue entry, resets
`tries`, and attempts at once. `queueScanStorage` at task start walks every
identity's conversations and queues each outbound whose status is in progress
with `tries < 255`, so a reboot mid-delivery resumes with a fresh timeout rather
than leaving the message QUEUED on screen forever; `resolveOutboundWire` bumps
the conversation directory only for a record with no `message_id` yet, so the
re-pack such a message needs (the RAM outbox is empty) is not counted twice.

**The conversation directory is bumped on all four paths**, because the preview
is the last message whoever wrote it and `count` is every message either way:
`resolveOutboundWire` at pack time, `onInboundLxm` on receipt, the proxy `MSG`
handler for proxied inbound, and `proxySend` for proxied outbound. That last one
is not optional — a proxied send never packs here, so without it a proxied
conversation only ever caught what the peer sent and every row read as if the
peer spoke last. Each path bumps once, guarded by the field the bump itself
writes: `message_id` for the local send, `recv_ts` for the proxied one.

DIRECT uses **persistent per-peer conversation Links**: the first DIRECT send
to a peer opens a Link (`rnsdLinkOpen(peer, "lxmf.delivery", …,
tag="lxmf.id<n>.<mid8>")`) that is kept and reused for the whole chat, in
both directions, reaped by `convReap` past `s.lxmf.link.idle_s` (default
600 s). Because `RNSD_PORT_LINK` has no `OUT_RESULT`, the 1 Hz
`resolveDirectSends()` ends as `sent`/`delivered` from
`rnsd.links.<tag>.{state, tx_packets, tx_proven, proof_timeouts, last_error}`
(baselines captured at send time) and the Resource ACK
(`RNSD_LINK_RESOURCE_OUTBOUND_DONE`) is proof-grade.

### Ping

`cmd.ping` rides the same `OUT_PACKET` path with a 32-byte wire (`peer_dest ‖
our_dest`), so rnsd strips the leading destination and the peer's plaintext is
exactly our `lxmf.delivery` hash: the peer's lxmf names it as a probe and drops
it after its rnsd has proved it. The probe measures the round trip and hop
count, and the record is that and nothing more:
`lxmf.ping.<peer>.{state,ts,rtt_ms,answer_ms,hops}`.

`rtt_ms` is written only from a measurement: `rnsd.links.<tag>.rtt_ms` (µR's
timing of the handshake, for a probe that dialled) or `.tx_rtt_ms` (its timing
of the packet proof, for one riding an open link). `answer_ms` is the press to
the outcome and is always written. Deriving the first from the second is wrong
twice over: it reports a cold path table as a 30-second round trip, and the
1 Hz tick it would be timed on rounds a fast link up to a whole second.

The radio's own reading of the link sits beside it but is never copied into it.
`lxmfPingLink` (lxmf.h) reads it at render time through `lxmfPeerMeas`, from
iface-lora's per-peer publication (`lora.<n>.meas.<slot>.*`: the slot whose
`tags` holds the first six hex characters of the peer's destination hash), and
turns it into the lines the contact page, the screen and the console print, so
none of them describes the measurement in its own words. Each direction is a
path loss with the reading it was measured from — its signal-to-noise and the
power that frame went out at — and each exists only where SUPE has measured that
direction; a peer outside the protocol states no power and so has neither, and
what it gets is `rssi`/`snr`/`txp`, what this radio read and sent at. The
reading shows under **every** outcome, not only `ok`: it
measures the link rather than the probe, and a timeout over a peer being heard
at −95 dBm is a different fault from a timeout over a peer never heard at all.

**A press always answers, and the button is never disabled.** The probe does
not depend on `id.handle` at all — it is a link, and a link is dialled with the
identity rather than through the registration — so a proxied account, or one
whose rnsd registration has not come up yet, probes exactly like any other. The
press still retries `connectOurDest` on the way past, since a ping during
rnsd's startup window is a good moment to bring the mailbox up. What it must
not do is report the identity as not connected: a proxied account is reachable,
its messages flow, and the contact is not implicated either way.

The in-flight probe is one `ping_t` per identity, drawing its `send_id` from the
same counter as messages; `pingApplyOutResult` / `pingApplyOutStatus` claim that
`send_id` **before** the outbox lookup, so the two never confuse each other.
`SENT` is not an outcome (rnsd follows it with a second result when the proof
lands or times out). Pressing again supersedes rather than queues — a
measurement the user is watching should be the newest one, not the oldest
queued — and `pingAbandon` is what supersede means: the slot is dropped
*without settling* (a stale result must not overwrite the one being waited
for) **and the link the old probe dialled is disconnected**. A probe's link is
the probe. rnsd holds a Link for exactly as long as the consumer's ITS handle
and refuses that link's tag while the handle lives, so a forgotten handle is
both a link keepaliving with nobody to answer for it and a tag that fails every
later probe of the same contact at the dial. The tag carries a rotating
counter (`lxmf.ping<n>.<peer8>.<xx>`) besides, so no probe can inherit the name
— or the leftover `rnsd.links.<tag>.*` tree — of the one before it. `pingTick` on the 1 Hz pass ends as `timeout` at `pingTimeoutS()`, which
covers the one case rnsd emits no result for at all: a send parked on a path
search that never resolves. That deadline is **derived from the thing it is
waiting on** — rnsd's path budget (`rnsdPathBudgetS`) plus
`LXMF_PING_HANDSHAKE_MARGIN_S` — because a probe with no link to ride waits on
rnsd's path search first, and a deadline shorter than that search declares a
probe dead while rnsd is still legitimately looking. It also has to stay inside
`s.rnsd.proof_timeout_s`, or the probe reports `no-proof` for a proof still in
flight. A late result for an abandoned probe falls through to `applyOutResult`
and logs an unknown-send_id line at verb level.

**The radio's reading is not part of the probe.** `pingSettle` writes only
`state`, `ts`, `answer_ms`, `rtt_ms` and `hops`; the path losses and levels are read live
from `lora.<n>.meas.*` by `lxmfPingLink` at render time. iface-lora republishes
those on its own 15 s beat, so a snapshot taken at settle was stale as soon as
the radio heard the peer again — and on a first probe it was empty, the link
having come up seconds earlier. The LCD's contact-info label therefore watches
`lora.<n>.meas_gen` as well as `lxmf.ping`, guarded on the page being open, so
the line appears when the beat publishes rather than only on the next probe.
The LCD subscribes to that counter rather than to the `lora.<n>.meas` prefix,
here and for the signal bars, because the prefix sends one notification for
every changed field. A fresh neighbour table changes every field of every slot
at once, which is more than the lcd task's inbox drains inside the storage
notify bound, and the excess is dropped.

## 7. Inbound lifecycle

`onInboundLxm` (fed by `IN_PACKET`, inbound-Link, and inbound-Resource):

0. Exactly `2 × 16` bytes is a **Ping probe** (dest ‖ src, nothing after) — log
   and return. rnsd has already proved it on hand-off, which is the whole answer
   the prober wanted; naming it here is what keeps a probed peer from logging a
   malformed-wire warning per press.
1. Length ≥ `LXMF_OVERHEAD = 112`.
2. `wire[0..16] == id.dest_hash` (else rnsd routing weirdness — warn, drop).
3. `rnsdRecallPubkey(src_hash)`; if absent → buffer the wire in the
   per-identity `pending_verify` queue (25 deep, 30-min TTL, oldest evicted at
   the cap) and `rnsdRequestPath(src_hash)`, then **return**.
   `drainPendingVerify` (announce-fanout) and the 1 Hz `drainAllPendingVerify`
   backstop replay it through this same path once the sender is recallable.
4. If a stamped payload (`0x95` header), `lxmSplitStamp` rewrites it back to
   the unstamped `0x94` form to recover the exact bytes the sender signed.
5. Verify Ed25519 over `dest||src||packed||SHA-256(...)`. Bad → drop.
6. `message_id = SHA-256(dest||src||packed)`, hex64.
7. Dedup: in-RAM ring (`s_dedup_ring`, 64 entries) **and** storage existence
   (`…msgs.<peer>.<mid>.stage`, authoritative and reboot-durable).
8. If `s.lxmf.enforce_stamps`, validate the stamp against our advertised
   `s.lxmf.stamp_cost`; drop post-dedup if missing/under-cost.
9. `lxmParsePayload`; persist under `…msgs.<peer>.<mid>.*` (`<peer> = src`)
   with `stage=received`, `dir=in`, `read=0`; stub `contacts.<src>`
   (trust=0, copy `display_name` from the heard-peer list if heard);
   refresh `last_seen`; play the notification sound if enabled; `received++`.

## 8. Stamps

Hashcash PoW per the reference LXStamper: a 32-byte nonce chosen so that
`SHA-256(workblock || nonce)`, as a big-endian 256-bit integer, is
`≤ 2^(256 − cost)`. The `workblock` is an HKDF-SHA256 expansion of a 32-byte
seed, 256 B per round over a round count fixed per stamp kind (both ends must
derive the identical block — *not* a tunable; last bullet). Rounds are derived
independently and consumed strictly in order, so `absorbWorkblock` streams the
block through the running SHA-256 256 bytes at a time and never holds it —
neither path allocates. Implemented in `lxmf_stamp.cpp` with self-contained
SHA-256/HMAC/HKDF kept off the shared hardware SHA engine.

- The stamp is payload element **[4]**, appended **after** signing, so it is
  neither signed nor part of `message_id`. On the wire a stamped payload is a
  5-element fixarray (`0x95`); inbound, `lxmSplitStamp` rewrites the header
  to `0x94` to recover the signed bytes.
- **Generation** (`s.lxmf.generate_stamps`) runs only when the recipient's
  announce advertised cost > 0. The block is absorbed once into a cached
  midstate, and each nonce attempt compresses only the final 64-byte block.
  ~4 s on a T-Deck (the absorb dominates), yielding ~every 500 ms. A peer cost
  above `LXMF_STAMP_MAX_COST = 18` is refused (sent unstamped).
- **Validation** (`s.lxmf.enforce_stamps`) is one workblock absorb plus one
  hash, whatever the cost; also yields ~every 500 ms.
- The workblock round count is a per-kind protocol constant
  (`lxmf_stamp.h`): 3000 (768 KB) for a recipient delivery stamp over the
  `message_id`, 1000 (256 KB) for a propagation-node stamp over the
  `transient_id` (§8b). Both calls take the count as a parameter,
  defaulting to the delivery value.

## 8b. Propagation-node client

Client-side support for classic `lxmf.propagation` store-and-forward
nodes (reference LXMRouter 0.9.8), in the "propagation-node (PN) client"
section of `lxmf.cpp`. The node list is client-owned plain config
(`s.lxmf.pn.<i>.{hash,name,check}`, `i` 0..`LXMF_PN_MAX`-1 = 7,
index-ordered, non-32-hex hash = free slot); the firmware only reads it,
so the UIs mutate it by plain rewrites.

**Upload** (`pnUploadStart`, from `cmd.send = <peer>/<key>/pn:<hash>`;
explicit-only — no automatic fallback):

1. Resolve the wire via `resolveOutboundWire` (shared with `processReady`:
   RAM-outbox reuse, else pack + delivery-stamp + one-time record persist).
2. `lxmf_data = wire[0:16] || rnsdEncryptFor(peer_pubkey, peer_dest, wire[16:])`;
   `transient_id = SHA-256(lxmf_data)`. Passing the dest hash is what makes
   this encrypt to the recipient's announced ratchet: the blob sits on the
   node until they collect it, so a later leak of their identity key must not
   open it.
3. Pay the node's announced propagation stamp: cost is element `[5][0]`
   of the node's 7-element announce app_data (`pnParseNodeAppData`; the
   whole shape is `[legacy_false, timebase, active, per_transfer_kb,
   per_sync_kb, [cost, flexibility, peering], metadata]`). PoW over the
   transient id with the 1000-round workblock; unknown announce → send
   unstamped (a cost-enforcing node rejects — never guess a cost); cost
   above `LXMF_PN_STAMP_MAX_COST` (20) → unstamped with a warning. The
   stamp is appended to `lxmf_data` *after* the transient id is taken.
   `s.lxmf.generate_stamps` does not gate this one — it governs the
   recipient delivery stamp inside the packed wire (§8), which a node
   upload carries unchanged.
4. `propagation_packed = msgpack([timebase_f64, [lxmf_data]])`, size-gated
   on the announce's per-transfer kB.
5. A fresh link (`lxpn.<seq>`, aspect `lxmf.propagation`), one link packet
   when ≤ `LXMF_PN_PKT_MAX` (360 B) else a Resource
   (opaque ids 0x20000+ so aux matching can't collide with send_ids or the
   proxy's 0x30000+ range). rnsd's pre-active outbox buffers either.

Settle: the node's packet proof (the `rnsd.links.<tag>.tx_proven`
counter, baselined at send and polled on the maintenance tick — 1 Hz with a UI
watching, 5 s without — plus checked in the disconnect
callback — the node proves then drops the link) or the Resource
OUTBOUND_DONE → **`ON_PN`** (terminal, tries=255 via `msgFail`, counts as
`sent`): a propagation node never proves delivery to the sender, the
recipient pulls on its own sync. Proof timeout / link failure / TTL
(`LXMF_PN_UP_TTL_S` = 90) → `PN_FAIL`; an error link-packet
(`msgpack([errcode])`, e.g. 0xF5 invalid stamp) → `PN_REJECTED`. Two
concurrent upload sessions (`LXMF_PN_UP_SESSIONS`); a third → `OUTBOX_FULL`.
Pre-flight failures: no cached recipient pubkey (step 2 can't encrypt) →
path request + `PN_FAIL`, over the node's per-transfer limit (step 4) →
`TOO_LARGE`, link-open refusal → `LINK_OPEN_FAIL`. `pnUploadStart` owns
every one of them, so no caller has to.

**Sync** (`pnSyncAdvance` + `pnRequestAux`): one session at a time walks
a (node × identity) queue, fed by the periodic scheduler
(`s.lxmf.pn.check_interval_s`, default 1800, first pass ~2 min after
bring-up; 0 = manual) and the `lxmf.cmd.pn_sync` command key ("all" =
check-marked nodes — or *every* configured node when none is marked, since
asking and getting nothing is the one useless answer — or one 32-hex node).
"all" stands in for this interval's periodic pass, so it re-arms
`s_pnNextCheck_s` a whole interval out (`pnRearmNextCheck`); a single-node
sync doesn't, being a partial check. The frontends' one manual trigger is
the messenger's envelope button (shown while the list is non-empty); the
settings pane owns the list and the interval only. Per session: open a link with
the identity's key, wait for `rnsd.links.<tag>.state == active`,
`rnsdLinkIdentify` (the node serves only the `lxmf.delivery` dest derived
from the identified identity), then loop `/get` request rounds via
`rnsdLinkRequest` (responses land as `RNSD_LINK_REQUEST_RESPONSE` auxes
on the shared `RNSD_LINK_RESOURCE_AUX_PORT`, dispatched ahead of the
resource logic in `onResourceAux`):

- `[nil, nil]` → the node's held transient-id list (or a bare msgpack
  error int: 0xF0 not-identified, 0xF1 no-access, 0xF6 throttled).
- `[wants, haves, limit_kb]` → the wanted blobs (node deletes the haves).
  ITS_MAX_MSG_DATA (320 B) caps the inline request at ~8 bin32 ids, hence
  `LXMF_PN_FETCH_MAX` 6 + `LXMF_PN_HAVES_MAX` 2 per round and the loop
  (≤ `LXMF_PN_SYNC_ROUNDS_MAX` rounds, `LXMF_PN_SYNC_TTL_S` = 180 budget).
- `[nil, got]` → delete-confirm for what was ingested; its response chains
  into the next list round until a round yields nothing new.

Each blob (`pnIngestBlob`): leading dest16 must match the session
identity, `rnsdDecryptSelf` the rest with that identity's own dest hash so the
destination's retained ratchets are tried (the node strips the stamp before
serving), rebuild `dest16 || plaintext` = the normal LXMF wire, and feed
`onInboundLxm` — verify/dedup/store as any inbound. `s_pnSeenTids` (RAM,
capped 512) filters re-served ids out of later wants; the message-id
dedup is the authoritative backstop. Results are published to
`lxmf.pn.<hash>.{last_check_s,last_err,last_got}` and the in-progress
node to `lxmf.pn.sync`.

## 8c. Proxy client

```
role == client?     no  → this device registers + announces; nothing below runs
 ↓ yes (or a handshake is in flight)
Channel to s.lxmf.id.<n>.proxy_dest, aspect lxmproxy.server, identified with
the ACCOUNT key                       → rnsd.chan.<tag>.state == "active"
 ↓
S→C HELLO [label, limits, serving?]
 ↓ serving == 0 and provisioning      → C→S HANDOVER [privkey, name, ratchets]
S→C SERVING ok                        → deregister our dest, role := client,
 ↓                                       forget secrets.rnsd.ratchets.<dest>
S→C MSG / BODY / STATUS / STATE
                    C→S SEND / FETCH / HANDED / CONFIG / DROP / RETRY
 ↓ cmd.proxy_off
C→S RELEASE → S→C RATCHETS            → write the record back, role := off,
                                         re-open the dest, announce
```

The client half of the LXMF proxy, in the "LXMF proxy client" section of
`lxmf.cpp`. The server is the [lxmproxy](../lxmproxy) straddle; the frames are
`lxmproxy_wire.h`, which lives here so a client needs no dependency on it.

**The invariant.** At every moment exactly one device registers and announces
the account's `lxmf.delivery` — never zero, never two. `s.lxmf.id.<n>.proxy_role`
(`off` | `server` | `client`) is one enum precisely so the both-ends-registered
state is unreachable. Three call sites read it and nothing else has to:
`connectOurDest` (a client registers nothing), `sendAnnounce` (a client
announces nothing) and `processReady` (a client sends over the Channel).

**Approval is waited out, not polled.** A server whose operator has not approved
the account answers `SERVING [ok=0, hold=1]`, and `hold` is what keeps the
client on the Channel in `PROVISIONING` with its handshake deadline suspended —
what is being waited on is a person, not a protocol answer. The server sends a
fresh `HELLO` the moment the operator approves (`sessHello` from the
`serves_dirty` pass) and the client answers it with the `HANDOVER`. Without
that, the client gave up on the first refusal and the user had to ask to be
proxied twice: once to make the request appear, and again after approving it.
`hold=0` is a real refusal — no free identity slot — where asking again changes
nothing, and there the client does stop. `cmd.proxy_off` cancels a wait that is
never going to end; while provisioning this device is still the registrant, so
cancelling is local and immediate.

**Both transitions are handshakes**, with the pending phase in RAM only
(`proxy_t::phase`). The durable role never sits in one, so a reboot mid-handshake
resumes as whichever end is registered — always the safe one. Provisioning keeps
this device registered until `SERVING`; releasing keeps it proxied and fully
working until `RATCHETS`.

**Re-registering is deferred, not immediate.** rnsd deregisters asynchronously on
its own task, and opening a destination that is still registered yields a silent
outbound-only handle. So `proxyUnregisterOurDest` closes the handle and
`proxyArmReopen` stamps `reopen_at_s`; the 1 Hz tick calls `connectOurDest` once
the slot has certainly cleared, and that re-issues `rnsdDestListenLinks` as it
does on every open. `s.lxmf.id.<n>.enabled` never unregisters anything, so
`proxy_role` is the first code path here that does.

**`ready`, not `up`, is the frontend gate.** Deregistering clears
`lxmf.id.<n>.up`, and for a `client` slot that is the permanent steady state,
not a stage it is waiting to leave — so a UI gated on `up` presents a working
account as one still coming up, with a dead composer and (in the browser, where
windows are mounted per usable identity) no window at all. `publishReady` folds
the two facts into `lxmf.id.<n>.ready` — `up` OR the role is client — written
by every edge that can move either input plus the 1 Hz `proxyPublish`, so no
surface re-derives the rule. `processSend`'s own `id.handle < 0` check stays as
the backstop it always was, now reached only by the CLI or a race.

**Ratchet state moves with the key — all of it.** Peers encrypt opportunistic
packets to the ratchet in the last announce they heard, and only that ratchet's
private decrypts them. rnsd keeps a destination's whole retained set in one
record, `secrets.rnsd.ratchets.<dest_hex>`, applied when the destination opens;
`HANDOVER` carries it verbatim, the server writes it before opening
`lxmf.delivery`, and this end forgets it once serving is confirmed (everything
that arrives from then on comes decrypted over the Channel). `RATCHETS` hands it
back the same way.

**The Channel is held permanently** while the client is online, so push is live.
It cannot live in the conversation-link pool: `s.lxmf.link.idle_s` and the
four-link LRU cap exist precisely to kill long-held links. Liveness is µR's own
keepalive (two to six minutes, RTT-derived) surfacing as the Channel's
disconnect; there is no application heartbeat. Reconnect backs off from
`LXMF_PROXY_BACKOFF_MIN_S` (5 s) to `LXMF_PROXY_BACKOFF_MAX_S` (300 s), and the
floor is short because a proxied client with no Channel is one whose mail is
piling up elsewhere.

**Acks are explicit and after persist.** rnsd proves a packet the moment the
hand-off to the consumer task succeeds, before anything is stored, and a
Resource's conclusion is likewise pre-persist; neither is a handover ack.
`HANDED` goes out only once the record is in storage **with its body**, which is
what stops a withheld body being deleted before anyone fetches it —
`proxyStoreInbound` returns false for a metadata-only write and the `BODY`
handler sends the `HANDED` instead.

A `STATUS` gets no such frame back, and the asymmetry is the point: `HANDED`
says strictly more than the Channel's proof does, and mail is worth a frame to
say it was kept. A status word is not — losing one costs a checkmark. The
Channel proves every envelope or tears the link down trying, so the server
learns this device has a `STATUS` from `rnsd.chan.<tag>.outstanding` reaching
zero. Frame type 10 (`SETTLED`) is retired.

**A reconnect sweeps the delivery queue at once.** The queue's own cadence
(`s.lxmf.delivery_interval`, ten minutes) is sized for a peer that may be
unreachable for hours; a server whose Channel has just come back is
demonstrably there, so the `proxyReady` rising edge arms the sweep for the same
1 Hz pass rather than leaving outbound waiting out the interval.

**No cursor.** What is left is what is owed. The server offers each inbound
once (`offered` on its own record) and this end dedups on `message_id` anyway. A
record held with `body_absent` set is *not* a duplicate — it is a pending fetch,
so the metadata is refreshed and the body still awaited, and no `HANDED` goes
back until the body is actually here. That last part is why the offer must be
said once and not on a timer: a withheld body cannot be acknowledged until
somebody downloads it, so anything keyed on the acknowledgement alone
re-announces it forever.

**One STATUS per outgoing message, and it is the outcome.** The server relays a
status only once the record has stopped moving — `lxmfStatusIsVerdict()`, shared
by both ends, is the test. Its own progress through `REQUESTING_PATH`,
`SENDING`, `AWAITING_PROOF`, `RETRYING_LINK` is commentary on work this device
cannot join in with and cannot act on, and relaying each move of it spent four
frames of a 4 kbps radio saying so. A non-verdict that arrives anyway is logged
and ignored.

**`ON_OUR_PROXY` is reached without a frame.** The Channel is proved end to end
and retransmits until it is, so a `SEND` that has gone out is a `SEND` the
server has: the client writes `ON_OUR_PROXY` itself the moment the frame is
away, through `msgFail` (status + `tries = 255`: out of our hands). Nothing goes
back in either direction: not when the `SEND` leaves, and not when the verdict
lands. The server deletes its record off its own Channel's delivery proof.

**`SENDING_TO_PROXY` is the Resource case alone.** A frame over
`LXMF_PROXY_MSG_MAX` crosses as a Resource, which is proved part by part and can
fail halfway, so it stays in progress (`statusInProgress`) and in the queue
until rnsd echoes `RNSD_LINK_RESOURCE_OUTBOUND_DONE` against the `opaque_id`
it went out under — `s_proxySends` is what holds the correlation. A failed
transfer goes back to `QUEUED` for the next sweep; a Channel that closes with
one in flight drops the correlation and leaves the record in the queue, where an
interrupted transfer belongs. A Resource that did not complete was never handed
to the server's consumer, so the re-send collides with nothing.

**The verdict collapses too**: `DELIVERED` → `OUR_PROXY_DELIVERED`, anything
terminal and unhappy → `OUR_PROXY_GAVE_UP`, with the server's own `LxmfStatus`
written verbatim to the record's `proxy_status`. That field is the whole reason
the collapse costs nothing: the conversation shows one ✕, and the detail page
says which failure it was. Two statuses stay outside the five because they are
not verdicts on reaching the recipient — `CANCELLED` (our own doing, from either
end) and `PROXY_REFUSED` (the server would not take it), which is trouble
reaching the proxy and has to read as itself.

**An open conversation link outranks the proxy, and is the one thing that gets
past `id.handle < 0`.** A proxied identity has no destination registration, and
`processReady` refuses to send without one — except along the link route, which
never touches `id.handle`: the packet goes out on the link's own ITS handle and
settles on the link's delivery-proof counters. So the diversion to `proxySend`
is conditional on there being no live link (`convGet(..., open_if_missing =
false)`), and where there is one the send falls through with `use_direct` forced.
Forced rather than chosen, because the method spectrum has nothing left to
choose between: the opportunistic half of it goes through the registration the
proxy holds.

Both directions record `via_link` on the message. Outbound at the point the
link branch commits; inbound through `onInboundLxm`'s defaulted `via_link`,
which only the conversation link's own receive path passes as true.

**Ping is a link when there is no destination to probe from.** Proxied,
`pingStart` dials `lxmf.delivery` on the account's identity with a
`lxmf.ping<n>.<peer8>.<xx>` tag and settles on `rnsd.links.<tag>.rtt_ms` when
the state reaches `active` — µR's own measurement of the establishment
exchange — then drops the link. Where a conversation link is already open the
probe rides it as a 32-byte packet and settles on the same `tx_proven` /
`proof_timeouts` counters a direct message does, baselined before the send,
reading its round trip from the `tx_rtt_ms` rnsd publishes with the increment. `link_handle >= 0`
is what distinguishes the two: a probe that dialled owns its link and must take
it down, one riding somebody else's must leave it standing. The unproxied path
is unchanged — a registration is there, and one packet is cheaper than a
handshake.

**Frames over `LXMF_PROXY_MSG_MAX` (300 B) ride a Resource** on the Channel's
hidden Link (`rnsdChannelSendResource`, rns §12). Inbound ones arrive on the
shared `RNSD_LINK_RESOURCE_AUX_PORT` and are told from every other consumer's
transfer by `rnsd.chan.byid.<link_id>` → the tag; opaque ids are 0x30000+.

**CONFIG is pushed on change, not subscribed.** `proxyConfigSig` folds the
account-scoped values into one string on the 1 Hz tick and pushes when it moves.
Widening lxmf's storage subscriptions to `s.lxmf.*` for this would reintroduce
exactly the self-notify churn §3 exists to avoid.

**The heard-server list** is a second announce fan-out subscription, filtered
to `lxmproxy.server`, bounded at `LXMF_PROXY_MAX_HEARD` (16, least-recently-heard
evicted) and published as `lxmf.proxies.<dest>.{label,last}` plus the finished
`lxmf.proxies_text`. Nobody types a hash.

**A peer that is another identity on this device never goes near the network.**
Reticulum keeps no path to its own destinations, so `ourDestTrySend` would park
the send on a path request for an address inside this very box and it would sit
`REQUESTING_PATH` until the delivery timeout. `processReady` therefore checks
the packed wire's destination against every loaded slot first and, on a match,
hands it straight to that slot's `onInboundLxm` — verified, dedup'd and stored
exactly as an inbound message from the air. `DELIVERED` there is stronger than a
proof, not weaker: the message is in the recipient's store, which is the thing a
proof is evidence of. Verification needs the sender's key, and a node never
hears its own announces, so `publishIdentityAddresses` seeds each identity's
own (dest → pubkey) into rnsd's directory with `rnsdSeedPubkey` — the
off-network case that call exists for. A proxy server makes all of this
ordinary: it hosts somebody's account beside its operator's own identity.

**The accept gate** (`applyAcceptGates`) mirrors `lxmf.id.<n>.accept` onto
`rnsdDestSetAccept` for the identity's own destination. Only lxmf holds that
handle, which is why a server that has run out of room for an account asks
through a key rather than calling rnsd itself. The key is ephemeral: a fresh
boot accepts.

## 8d. Groups

```
member A ─ LXM ──────────────► group g      verify, dedup, A ∈ members?
                               g ─ LXM ───► B, C, …   "<A's name>: <text>"
                                            FIELD_GROUP [A[0..2], mid[0..2]]
member B ─ LXM, REPLY_TO B's copy ──► g     which message is that? (A, mid[0..2])
                               g ─ LXM ───► A   REPLY_TO mid
                               g ─ LXM ───► C   REPLY_TO the id of g's copy to C
member B ─ "/info_ 3a91f0" ──► g            scan its copies with orig_id 3a91f0
                               g ─ LXM ───► B   ""
                                            FIELD_GROUP [g[0..2], 3a91f0, INFO, C[0..2] st …]
member B ─ "/leave" ─────────► g
                               g ─ LXM ───► every member, B included   "B left"
                                            FIELD_GROUP [g[0..2], random, LEFT, [B]]
                               member := 0
```

In the "groups" section of `lxmf.cpp`. A group is a slot with
`s.lxmf.id.<g>.kind = group`; its members are its own contacts with
`member = 1`. `onInboundLxm` hands a group slot's verified, de-duplicated mail to
`groupFanOut` instead of storing it. What stays in the group's store is a body-
less dedup marker per inbound and one outbound record per copy sent on, each an
ordinary message the delivery queue owns; `groupPrune` drops anything older than
three days, hourly.

**Ids are 3 bytes.** A message is named in a group by the first 3 bytes of its
writer's `message_id` — `orig_id` on every copy, the argument of `/info`. Every
member's copy is signed separately and has a `message_id` of its own, so the
writer's is the one name they share; 3 bytes of it, not 32, is what keeps a
group message inside one LoRa packet. A collision costs a merged receipt, which
is accepted. The writer is named by the first 3 bytes of their dest, and those
never collide: `groupApplyMembers` refuses a newcomer whose 3 bytes are another
member's or the group's own.

**`FIELD_GROUP` (`0x0B`).** On a member's message sent on: `[from b3, orig b3]`.
On what the group itself says: `[g b3, id b3, event, data]`, with
`LXMF_GROUP_EV_*`:

| event | id | data | to |
|---|---|---|---|
| 1 added / 2 removed / 3 left | random | `[dest b16…]` whom | every member, and whoever just left or was removed |
| 4 deleted | random | `[]` | every member |
| 5 info | the asked id | bin, 4 B per copy: dest[0..2], LxmfStatus | the asker |
| 6 members / 7 member | random | `[[dest b16, name]…]`, then the group's name as a 5th element | the asker |

**A hidden name** (`hide_name`, the default): the group announces `[nil, 0]`, and
the members answer is how a member learns what it is called — `groupHear` puts
it in the group contact's `display_name`, which an announce without a name never
overwrites. An imported group starts hidden, so a proxy's first announce of a
group says nothing before the owner's `CONFIG` has said whether it may.

The text of every one of these is what any client shows; the field is what
reticulous acts on.

**Replies are rewritten per recipient.** `FIELD_REPLY_TO` is the full 32 bytes
inside a group as anywhere, so other clients draw a group reply as a reply. What
a member's reply names is that member's own copy, which nobody else holds, so
`groupFanOut` asks `groupReplyTarget` which message that is — the copy the group
sent the replier (its stored `group_from` and `orig_id`), or the replier's own
message to the group (its dedup marker, keyed by that very id) — and then
`groupCopyFor` gives each recipient the `message_id` of theirs: the writer's
original for the writer, the group's copy to them for everyone else. Either
lookup fails once `groupPrune` has dropped the records, or for a copy not yet
packed; that recipient then gets the reply without `REPLY_TO` and with its
`REPLY_QUOTE`, if it has one, which every reticulous frontend draws unchecked
(§4).

**The commands** (`groupCommandOf`) are plain text a member sends the group —
"/leave", "/members", "/member <6 hex>", "/info <6 hex>" — so any client can use
them. The group answers and does not send them on. The three that answer with
data take a trailing "_" ("/info_ 3a91f0") for an answer with empty text and
the field alone; reticulous sends only those, since it reads the field and the
sentence is air it would not show. `/info` reads the group's own
outbound records for that `orig_id` (`groupReceipts`): one per member it sent
the message to, while `groupPrune` keeps them. Reticulous writes its commands
with `command = 1` (`groupSendCommand`): never drawn, never the conversation's
preview, and queued like a group copy.

**A member's device** (`groupHear`, for anything whose `group_from` is set):

- names the writer (`groupFromResolve`): the group itself when the 3 bytes are
  its own, else the member in `contacts.<g>.members` whose dest starts with
  them, else the 3 bytes followed by zeros — and then asks `/member_` for them,
  once a boot, and `groupFromBackfill` names every such record when a members
  answer lands. A proxied account does this on the owner's device, from `MSG`:
  the hosted account keeps no list and passes the 3 bytes on as they came;
- stores `group_from` / `orig_id` / `group_event` / `group_subjects` on the
  record and marks the contact `group`;
- on a notice naming it, or on `deleted`, moves `contacts.<g>.group_state` —
  `processReady` refuses to send to a group at left, removed or deleted;
- keeps `contacts.<g>.members`: asks `/members_` when added itself, `/member_`
  for each one added after, drops whoever leaves or is removed, and asks `/members_`
  once a boot when it knows none;
- takes an answer (5–7) without storing it as a message: `info` lands on the
  asking record as `group_receipts` and moves `group_receipts_ts`, so a page
  waiting on it sees it arrive; `members` / `member` replace or merge the list.
  An account hosted on a proxy (`proxy_role = server`) does none of this and
  stores everything, `group_data` included, for its owner's device to take from
  `MSG`.

The owner, where the group lives on its own device (`groupHeldHere`), asks
nothing: `group_info` reads the receipts straight off the slot, and
`groupApplyMembers` keeps its `members` current.

**Group copies are sent from the task loop, never where they are written.**
`groupPost` writes the record and queues it; `groupDrainSends` sends the queue
right after `itsPoll` returns. Where a copy is written is usually deep already —
a member's message delivered on this same device arrives inside its sender's
`processReady`, and a copy to another identity here is delivered inline in turn
— and sending from there overflows the lxmf task's 8 KB stack.

A message that already carries `FIELD_GROUP` is never sent on — no group feeds
another. "/leave" is told before the leaver's `member` goes to 0: the notice
goes to the members, and only while the leaver still is one does that include
the one device waiting on it. A removed member keeps its contact at `member = 0`, so the notice that
says so is addressed to it like any other message; dropping the contact would
have dropped that message with it.

**Notices are said where the group is registered** (`groupApplyMembers`,
`GroupTell`). On the owner's device when the group is its own; on the proxy when
it has been handed over, where `members_set` arrives as the owner edits and is
told, and `members_init` (the handover's list, no news to anyone) is not. The
owner's name in a notice is the `group_owner` slot's, or on a proxy the member
hosted beside the group.

**Deleting.** `group_delete` sets `ended` and says "deleted the group"; a group
at `ended` takes nothing. `groupReap` drops the slot once none of its outbound is
still in progress, or once `delivery_timeout` says none of it ever will be. A
proxied group puts `ended` in its `CONFIG`; its server says the notice and reaps
its own copy, and the owner's device drops its slot once that `CONFIG` has gone.

**Proxy.** `groupFollowOwner` (in the 1 Hz proxy tick) keeps a group where its
owner is: owner proxied and ready, group not → `ADOPT` on the owner's Channel,
then `proxy_on` to the same server; owner back to `off` → `proxy_off`. Owner
forced off → the group is forced off with it. A group's `HANDOVER` carries the
member list (non-empty is what makes the server import it `kind = group`), and
its `CONFIG` carries `display_name`, `enabled`, `members`, `ended` and `hide_name` — never the
device-wide stamp and propagation-node knobs, which are the owner account's.

## 9. Announces

`sendAnnounce(id)` builds msgpack `[display_name_or_nil, stamp_cost]` and
pushes `ANNOUNCE | app_data`; rnsd calls `listener_dest.announce(app_data)`.
That call SETS the identity's stored announce and nothing more — rnsd holds the
bytes and every interface's own beat airs them (rns/INTERNALS §4.1). lxmf has no
announce timer and no interval setting: it calls this once ~30 s after
bring-up, on `lxmf.id.<n>.cmd.announce`, and whenever what it advertises
changes — creating or importing an identity included, which is the one case
where nothing else would ever say the destination exists.

Inbound: lxmf subscribes rnsd's `RNSD_PORT_ANNOUNCES` fan-out filtered to
`lxmf.delivery`. rnsd forwards matches as
`hops(1)|dest(16)|identity(16)|pubkey(64)|ratchet(32)|app_data(N)`;
`onAnnounceFromRnsd` parses (`parseLxmfAnnounce` handles the app_data shapes
seen in the wild), skips own dests, and writes **one record per destination**
into the heard-peer list store. The ratchet is a frame field of its own —
all-zero when the peer advertises none — never something to pick out of
app_data; rnsd owns that slicing (rns/INTERNALS §4.2), and lxmf only mirrors
the value for the browser. What it is *for* — encrypting to it — needs no value
here: `rnsdEncryptFor` takes the peer's dest hash and looks it up itself.

```
lxmf.announces.<dest_hex>.{last,hops,cost,ratchet,name}   (schema 3)
```

`last`/`hops` are fixed-width and mutate in place on a re-announce (no record
rebuild); `cost` is a `SDB_FIXSTR` so its `-1` "unknown" command key round-trips;
`ratchet`/`name` are text. `ratchet` is written on every announce, empty
included — a peer that stops advertising one must stop showing one — while
`name`/`cost` are only written when present, so a nil-name announce
never blanks a name we already hold. The store is RAM-only (`persist=null` — gone on
reboot), browser-mirrored (the web On-the-Mesh view + ContactCard read it), and
**self-capping**: `STORAGE_DB_DROP` with `s.lxmf.max_announces` (default 2048,
256 with 2 MB of PSRAM) drops the oldest-inserted record when a brand-new dest would exceed the cap — no
walk, no manual eviction (the old `annCountAndMaybeOldest` LRU scan is gone; the
cap is fixed at registration). Reads go through `readAnnounce()` (one dest) and
`forEachAnnounce()` (accumulates a store's per-field callbacks back into a
record), so no code parses a packed string anymore.

Because the list is RAM-only, `onAnnounceFromRnsd` also writes the
announced name verbatim into `contacts.<dest>.display_name` of every slot that
has that contact — the announce is authoritative for the name (a nameless
announce leaves the last one standing rather than demoting the contact to a hex
hash), and this write is what makes it reboot-durable. Unconditional (no read-compare —
storage no-ops identical values); frontends therefore never need to promote
announce names into contacts themselves, they only fall back to the live
list for non-contact peers.

**The app_data is plain LXMF** — `[display_name, stamp_cost]` and nothing
else. It once carried a capability bitfield as element `[2]`, advertised on
every announce by every node; nothing ever read one back, here or anywhere
else, so the whole field is gone rather than left on the air unconsulted.
Elements past `[1]` are skipped rather than parsed: another implementation may
extend the array positionally, and an extension nothing here acts on must not
be able to cost us the name in front of it.

The double-encrypted inbound path stays and needs no announcement: a payload
that decrypts to an LXM for one of our destinations re-enters the normal
pipeline (`tryDoubleEncrypted`), whether or not anything advertised that it
would be accepted.

**Concurrency:** `AnnounceFanout::received_announce` runs on the **rnsd**
task (inside `Transport::inbound`) but only does `memcpy + itsSend(timeout=0)`
per subscriber; all heard-peer-list storage writes happen on the **lxmf**
task in `onAnnounceFromRnsd`. rnsd never touches storage in the announce
path, so announce traffic cannot overflow rnsd's recv queue.

## 10. Identity model

The schema is an array (`…id.<n>.*`, `n ∈ [0, LXMF_MAX_IDENTITIES = 10)`);
single-identity runs at `n = 0`. Each slot is fully compartmentalised —
contacts, messages, drafts kept separate by path; `destroyIdentity(n)` wipes
`secrets.lxmf.id.<n>.privkey`, `s.lxmf.id.<n>.*`, and `lxmf.id.<n>.*`, and
nothing outside the slot.

**Its record stores have to be named one by one.** The conversations
(`s.lxmf.id.<n>.msgs.<peer>`) and the contact directory
(`s.lxmf.id.<n>.contacts`) are structured-record-store *instances* (§11), and
only a key that names an instance exactly routes to one — deleting the
identity's config subtree does not reach them. So the destroy walks `contacts`
for its peers first, drops each `msgs.<peer>` by name, then the directory
itself. Miss that and the files outlive the identity on disk: the next identity
created in the slot inherits the previous one's messages and contacts, and a
later fetch can ship a destroyed slot's contacts store back into the browser
mirror. That is also why the browser counts a slot as an identity only when it
carries `s.lxmf.id.<n>.label` (the key the firmware writes on create/import)
rather than on the bare presence of the subtree — `identities` in
`browser/src/modules/lxmf.ts`.

LXMF owns its identities, not rnsd. It generates Ed25519+X25519 keypairs via
an `rnsd.h` helper on the lxmf task (no rnsd round-trip), stores them at
`secrets.lxmf.id.<n>.privkey`, and tells rnsd "use that key" at connect time
by passing the **storage key name** in the ITS payload — never the secret
bytes. rnsd never needs to know lxmf has multiple identities.

In-RAM per-slot state (`s_ids[LXMF_MAX_IDENTITIES]`): the `identity_key`
string (a storage path, *not* an `RNS::Identity`), the precomputed
`dest_hash[16]`, the ITS handle, the 8-deep outbox (`send_id → message key`),
and counters. `bootstrapFirstBoot` loads every slot from secrets; if none load
it auto-creates slot 0 ("main"). There is **no** auto-announce at boot: the
task arms one ~30 s after bring-up (§2), and a slot created or imported later
announces as it comes up, because nothing else would ever say it exists.

## 11. Storage schema

Frontends query by indexed fields (`peer`, `thread`, `stage`, `dir`,
`read`), not by key. Every `msgs.<id>.*` line below is
`s.lxmf.id.<n>.msgs.<peer>.<id>.*` on disk (`<peer>` = 32-hex destination =
the conversation subtree).

### Global (`s.lxmf.*`)

```
max_announces        2048   heard-peer list cap (0 = no eviction; 256 with 2 MB of PSRAM)
stamp_cost           8      advertised PoW cost (0–18; 0 = none)
generate_stamps      1      pay a peer's advertised cost when sending
enforce_stamps       0      drop inbound without a valid stamp for our cost
auto_ticket          1      no effect (tickets unimplemented; read by nothing)
link_timeout         0      conversation-Link establishment budget s (0 = rnsd derives)
link.idle_s          600    close a conversation Link idle past N s (0 = keep open)
delivery_interval    10     minutes between delivery-queue sweeps (§6)
delivery_timeout     60     minutes a message may stay queued before DELIVERY_TIMEOUT (§6)
sound                /fixed/lxmf/ding.wav   notification WAV
sound_enabled        1      play the notification sound on inbound delivery
debug.only_local     0      demote per-announce dbg lines to verbose
cli.selected_id      0      the CLI's selected identity
pn.<i>.hash          —      propagation-node list, index-ordered (i 0..7);
                            non-32-hex = free slot (client-owned, §8b)
pn.<i>.name          ""     optional display name
pn.<i>.check         1      poll this node for held messages
pn.check_interval_s  1800   propagation-node check cadence; 0 = manual only
```

`s.lxmf.max_resource_size` (262144, 49152 with 2 MB of PSRAM) is seeded by
lxmf and read by rnsd (the inbound-Resource
size gate), documented in [rns](../rns), not here.

### Per-identity (`s.lxmf.id.<n>.*`)

```
label · enabled (1) · display_name · default_method (auto or empty ⇒ global s.lxmf.default_method, default link-if-big)
proxy_role               off (default) | server | client — which device registers and announces this account (§8c)
proxy_dest               32-hex lxmproxy.server destination, while proxied
kind                     "group" on a group's slot (§8d); absent on an account
group_owner              a group's owning account slot, on the device that made it
ended                    a deleted group: wall-clock s it was deleted; 0 = live
hide_name                a group: 1 (default) = its announce carries no name
contacts.<m>.group       u8 1 = this peer is a group
contacts.<m>.group_state u8 that group as this account sees it: 0 member, 1 leaving, 2 left, 3 removed, 4 deleted
contacts.<m>.member      u8 in a group's own slot: 1 = a member; a removed one stays at 0
contacts.<m>.members     a group: its members as this account knows them, "hex32|name" lines
contacts.<m>.{hash,pubkey,nick,display_name,trust,last_seen,count,last_ts,preview,preview_mine,unread,read_ts,pn,kept}   (browser-mirrored record store, schema 2, one record per peer — NOT cfgRoot; firmware stubs on first inbound/outbound; display_name re-written from every announce; pubkey = X25519 ‖ Ed25519, 64 B, written from an announce or a message that verifies and handed back to rnsd's directory at boot (lxmfSyncContactKey), so a discarded directory image costs routes and not verification; pn = the client-set per-contact propagation node, all-zero = none; kept = 1 once cmd.prune has emptied the conversation, so the peer stays a contact at count 0 (both frontends list `count > 0 || kept`); count/unread are maintained counters — bumpConvDirectory adds on write and processDelete subtracts on a single-message delete, so neither is ever re-derived from the store)
contacts.<m>.self_destruct u32 the conversation's SELF_DESTRUCT, s; 0 = off. Set by cmd.self_destruct and by an inbound value that differs (sdHear); on a proxy server, also by the client's SEND, so both ends judge inbound against the same value

msgs.<id>.dir            in | out
msgs.<id>.status         u8 code — merged lifecycle stage + failure reason (see below)
msgs.<id>.tries          u8 attempt count; 255 is the ONLY terminal marker ("gave up")
msgs.<id>.body_absent    u8 1 = a proxy server withheld the body; the UI offers a download (§8c)
msgs.<id>.handed         u8 SERVER side: the client holds this record. Meaningless on a client
msgs.<id>.offered        u8 SERVER side: 1 = this inbound has been offered to the client. Said once; only the Channel dying with the frame in it un-says it
msgs.<id>.told           u8 SERVER side: the status last relayed to the client, +1 (0 = nothing told). Equal to `status + 1` means the client knows the latest — which is why a reconnect re-announces nothing
msgs.<id>.via_link       u8 1 = carried by a conversation link rather than through the address our proxy holds; drawn only while proxied
msgs.<id>.proxy_status   u8 CLIENT side: the server's own LxmfStatus behind an OUR_PROXY_GAVE_UP — which failure it stopped on. 0 = nothing said
msgs.<id>.body_size      u32 content length, whether or not the content is here
msgs.<id>.recv_ts        u32 monotonic received-time (never decreases); anchors date separators
msgs.<id>.peer           hex16 (redundant with the path segment, kept for indexed query)
msgs.<id>.title / content
msgs.<id>.reply_to       raw 32 B replied-to message hash (FIELD_REPLY_TO); all-zero = not a reply
msgs.<id>.reply_quote    the fragment of that message this one quotes (FIELD_REPLY_QUOTE), UTF-8; empty = quotes the whole message, and each end draws the preview from its own copy. Dropped on receipt above LXMF_REPLY_QUOTE_MAX (512 B), and shown only where it really occurs in the message `reply_to` names — or, with no `reply_to`, as it came
msgs.<id>.method         link-always | link-if-one-exists | link-if-big | opportunistic-or-fail (per-message override; auto/empty = none; legacy direct/opportunistic still parse)
msgs.<id>.ts             unix s (sender clock; can be wrong — recv_ts is the display anchor)
msgs.<id>.delivered_ts   u32 unix s the delivery proof finished DELIVERED; 0 = not delivered
msgs.<id>.read           inbound only, 0 | 1
msgs.<id>.message_id     raw 32 B SHA-256 (firmware)
msgs.<id>.group_from     raw 16 B FIELD_GROUP writer (the group itself on a notice); the 3 bytes the group named them by then zeros while this account knows no such member; all-zero = not a group message
msgs.<id>.orig_id        raw 3 B the first 3 bytes of the writer's own message_id — a group's name for it
msgs.<id>.command        u8 1 = a command we sent our group; never drawn, never the preview
msgs.<id>.group_data     an answer's data (/info, /members), kept only on a proxy for its owner
msgs.<id>.group_name     a members answer's group name, kept likewise
msgs.<id>.group_receipts "hex6:status,…" — who has this message, from /info
msgs.<id>.group_receipts_ts u32 moves with every /info answer
msgs.<id>.group_event    u8 a group notice: 1 added, 2 removed, 3 left, 4 deleted; 0 = none
msgs.<id>.self_destruct  u32 FIELD_SELF_DESTRUCT s; 0 = none. An outbound takes the contact's value when first packed (sdOutbound) and keeps it, so a re-pack yields the same wire; a server-hosted slot takes only what its client's SEND said
msgs.<id>.sd_note        u8 1 = this message set the conversation's timer (drawn as a notice line; alone when the body is empty), 2 = it came without the field while the conversation's timer was on (the "does not support" warning)
msgs.<id>.opened_ts      u32 unix s a frontend first drew it; 0 = not yet. Client-owned like `read`. self_destruct seconds after it, cmd.expire deletes the record (processExpire); the empty notice that set a timer has none of its own
msgs.<id>.group_subjects whom a notice names, comma-separated 32-hex
                         (group_event: 1 added, 2 removed, 3 left, 4 deleted, 5 info, 6 members, 7 member)
```

`body_absent` is a FIELD and not an inference: empty content is a legitimate
message, so absence cannot be read off the content, and the decision has to
survive a reboot mid-fetch. `handed` is what separates *owed* from *stored* on a
server, which is what makes deletion a policy rather than a wire rule (§8c).

`status` is a `uint8_t` enum (`LxmfStatus` in `lxmf.h`, mirrored numerically in
the browser's `lxmf.ts`) — the old free-text `stage` + `last_error` merged into
one code: lifecycle states (DRAFT…RECEIVED) then failure reasons (NO_PROOF,
NO_ROUTE, …). It replaces the variable-length `stage`/`last_error`/`attempts`
strings with two fixed bytes, so a retry sweep can rewrite a message's state
in place without relocating the record. `lxmfMigrateMsgs()` converts a v2 file
(old fixstr `stage`/`last_error`) in place on first open, peeking each file's
header (`sdbPeekHeader`) to dispatch convert / skip / warn, and stamps a
layout-keyed marker so it runs once. Every hdr_size change trips the store's
header check, so a layout still in the field needs a registered legacy hint
(`lxmfRegisterLegacyLayouts`) or its files load empty.

`<key>` is inbound → the real `message_id`; outbound → local
`o_<unix_ms>_<rand4>` (with `message_id` as a sidecar once packed).

Each conversation (`s.lxmf.id.<n>.msgs.<peer>`) is a **structured record store**
instance — one packed `lxmf/msgs/$1/$2.db.gz` file per (identity, peer), NOT a
cfgRoot subtree ([storage-internals §0](../spangap-core/docs/storage-internals.md)).
Callers keep using the same `s.lxmf.id.N.msgs.<peer>.<key>.<field>` key strings;
storage routes them to the store transparently and synthesizes the same change
notifications a cfgRoot write would. Message bodies are shipped to the browser on
demand (`{"fetch":…}` the first time a conversation opens on a stream), not on the
connect dump, and the device then keeps the last few conversations mirrored live
so switching back to one renders from the mirror with nothing re-shipped
(storage-internals §0, the open set); the
conversation *directory* (`contacts`) and the heard-peer list are separate
browser-mirrored stores (see §9 and storage-internals §0). Deleting a
conversation (or the identity) via `storageDeleteTree` drops the instance + its
file.

Two alternatives to the per-contact layout are finished. Having firmware scan
every `msgs.*` subtree for a bare `<key>` (so `cmd.*` values could omit the
peer) is rejected — it reintroduces exactly the O(all-messages) walk the
layout exists to avoid, which is why `cmd.{send,cancel,delete}` values carry
`<peer>/<key>`. Unifying `contacts.<peer>` and `msgs.<peer>` under a single
`peer.<peer>.*` tree (destroying a contact would drop their messages in one
op) is a real option but a wider blast radius — considered and deferred.

### Secrets / ephemeral

```
secrets.lxmf.id.<n>.privkey   128-hex Ed25519+X25519 (wiped by identity_destroy)

lxmf.up · lxmf.id.<n>.up · lxmf.id.<n>.ready · lxmf.id.<n>.dest_hash ·
lxmf.id.<n>.identity_hash ·
lxmf.id.<n>.last_announce_s ·
lxmf.id.<n>.stats.{sent,received,pending,failed}
lxmf.id.<n>.{proxy_state,proxy_link,proxy_text,proxy_label,proxy_quota}  (§8c)
lxmf.id.<n>.{proxy_offer,proxy_held}   the pane's two row gates, truthiness only
lxmf.id.<n>.accept                  0 gates this destination's inbound in rnsd (§8c)
lxmf.id.<n>.setproxy                the "use a proxy" form's command key; answers on
                                    .setproxy.{error,done}

lxmf.announces.<dest_hex>.{last,hops,cost,ratchet,name}   (RAM-only record store, §9 — not cfgRoot)
lxmf.proxies.<dest_hex>.{label,last}   heard lxmproxy.server announces (§8c)
lxmf.proxies_text                   the same, one finished line each

lxmf.pn.sync                        node hash currently being synced, "" idle (§8b)
lxmf.pn.<hash>.{last_check_s,last_err,last_got}   per-node sync results (RAM)

lxmf.ping.<peer>.{state,ts,rtt_ms,answer_ms,hops}
                                    latest probe (RAM, §6 Ping). The probe's own
                                    findings only — the radio's reading is read
                                    live from lora.<n>.meas.*, never copied here.
                                    rtt_ms only where something measured a round
                                    trip; answer_ms is always the press-to-outcome
```

Record store schema id 4 is reserved and must not be assigned to a new store.

## 12. Frontends

**Settings**: no panel and no pane — `straddle.yaml`'s `settings:` block
describes them and the build lowers it to both surfaces. lxmf.cpp holds the
other half: `lxmf.pnode.*` for the propagation-node collection (the 32-hex check
and the compaction on delete live in `onPnodeAdd`/`onPnodeRemove`),
`lxmf.identity.new` / `.import` for the two forms, and the finished strings the
rows render — `lxmf.id.<n>.used` as the slot gate, `label_text`, `state_text`,
`traffic`, and `lxmf.pnstat.<hash>` as each node's packed status pill.

**Browser** (`browser/`, `registerLxmf`): `modules/lxmf.ts` (Pinia + RPC),
`panels/MessagesWindow.vue` (chat window), and `components/lxmf/` (`PeerAvatar`, `ConversationList`,
`ContactCard`, `MessageBubble`, `Composer`, `AnnouncesView`,
`ConversationThread`, `GroupCreate`). `MessageBubble.vue` renders the stage glyph and shows
`last_error` as its tooltip.

The frontend write contract (`modules/lxmf.ts`, `CmdQueue`): a record write
plus its `cmd` command key must go as **one** `sendJson` nested patch — the
queue `deepAssign`s the record data and the command key into a single patch —
never two separate `set()` calls. Command serialization is **per `cmd` key**
(one queue per full command key path, so per identity too), not global:
different cmd kinds never block each other; only same-kind writes queue.
Completion is decided on the record's firmware-owned *effect* (e.g.
`message_id` appearing, or a `failed` stage) — never on the command key
disappearing, because ephemeral `lxmf.*` deletions are not propagated back
over the storage DataChannel, so "command key gone" is unobservable and using
it produced false send failures.

**What counts as a contact.** A contact is a peer with **at least one stored
message**, inbound or outbound — the directory's `contacts.<peer>.count > 0`.
The existence of the `contacts.<peer>` record is *not* the test: the record
also carries per-peer settings (`pn`) and the announced `display_name`, so
keying off it would promote a peer out of "On the Mesh" the moment anything
touched it. Both rails split on `count > 0` (browser `peerDirectory`, LCD
`rebuildList`), and every write a mere *open* performs — the read watermark
and unread clear in both frontends — is conditional on there being something
to change, so opening an on-the-mesh peer writes nothing at all.

**On-device LCD app** (`esp-idf/conditional/spangap-lcd/src/lxmf_lcd.cpp`):
the **LXMF** app — `class LxmfApp : public LcdApp`, constructed
`LcdApp({ .name = "LXMF", .iconBasename = "lxmf" })` and installed via
`lcdInstall(new LxmfApp())`. It and the `lxmf.url_lcd` subscription are wired by
`LxmfApp::appInit()`. The whole file lives under `conditional/spangap-lcd/`,
compiled only when the lcd straddle is staged, so **no `#if` guards anything**.

The settings pane is NOT here — it is described in `straddle.yaml`. The identity
blocks that used to be rebuilt in place by a `s.lxmf.id` subscription are now
ten static row blocks each gated on `when_key: lxmf.id.<n>.used`, which the
runtime shows and hides from the same subscription without anything being
destroyed under a live event. That is what removed the 150 ms deferred rebuild
(one create writes several keys in a bracket, and Destroy's own event would
otherwise have deleted the block it was running on) and the static literal key
tables it needed. The app reacts
to its `s.lxmf.id` / `lxmf.id` / `lxmf.announces` storage subscriptions and renders
outbound bubble glyphs with `LV_SYMBOL_OK` / `LV_SYMBOL_CLOSE`. The
`lxmf.url_lcd` handler calls `lcdShowProgram("LXMF")` then opens the thread,
both on the lcd task.

**Groups in the frontends.** Every account list in both (and nomad's identity
chooser) skips a slot whose `kind` is `group`; the settings blocks hide it
because the firmware publishes its `lxmf.id.<g>.used` as 0. "The open account
owns this group" is computed, not stored: a slot with `kind = group`,
`lxmf.id.<g>.dest_hash` equal to the contact and `group_owner` equal to the open
account. The owner's member list is that slot's own contacts directory with
`member = 1` — the browser fetches `s.lxmf.id.<g>.contacts` while the owner's
card is open, since the mirror otherwise carries only the open account's. A
message is a group member's when `group_from` is set and is not the peer, and a
notice when `group_from` is the peer. Neither frontend parses the "Name: "
prefix for anything but display: the name it shows is the open account's own
contact name for `group_from` when it has one, the prefix otherwise. Every
other member's view of the list is `contacts.<group>.members`, already in the
mirror. A record with `command` set is filtered out with the drafts. The
message page's receipts wait on `group_receipts_ts` changing from what it was
when the page asked — not on `group_receipts` itself, which an answer may leave
exactly as it was.

## 13. Maintainer pitfalls

- **mR `Log.h` macro clash.** mR declares `info/warn/error/debug/msg` as free
  functions in `namespace RNS` (with `#define msg`), and spangap's `log.h`
  macros corrupt them on parse. The top of `lxmf.cpp` does
  `#pragma push_macro` + `#undef` for each name around the mR-touching
  includes, then `pop_macro`. A build dying in `Log.h` means a missing
  bracket here.
- **`storageDeleteTree` wants a node path with NO trailing dot.**
  `deleteFromTree` does `strrchr(path,'.')` and detaches the segment after
  the last dot; a trailing dot detaches `""` → silent no-op (returns false,
  so not even the save-timer or browser-null-notify fire). `processDelete`
  builds its own dotless path; the trailing-dot `msgPrefix` is for
  `storageForEach`/`collectTokens` only. Don't unify the two — a trailing-dot
  delete silently frees nothing.
- **`storageForEach` returns leaves, not subtrees.** The CLI's
  `collectTokens` extracts the token between known prefix/suffix segments;
  there is no "list subtrees" API. `collectTokens("…msgs.")` yields the
  **peer** tokens (the conversation list), `collectTokens("…msgs.<peer>.")`
  the keys within one thread.
- **No retention/eviction on the message store.** Bodies live in the
  RAM-backed config tree on the small (~256 KB) `/state` partition;
  `s.lxmf.max_resource_size` (~the whole partition) is the only inbound gate.
  Sustained large inbound fills `/state`, which cascades (storage writes
  fail → ITS/CLI wedge → an rnsd path-table watchdog panic). This is a
  platform/storage gap, not an lxmf-protocol defect; the interim mitigation
  is `cmd.delete` housekeeping (including the bare-`<peer>`
  whole-conversation form).
- **`Identity::recall` cache.** rnsd raises mR's known-destinations cache to
  1000 so inbound from an infrequent correspondent doesn't drop on eviction;
  "inbound from unknown sender" for a peer that just announced may still be a
  cache miss.
- **Never construct an `RNS::Destination` here.** mR's ctor auto-registers
  with Transport; rnsd hosts the IN destination. lxmf only computes the dest
  hash as a static pre-computation for storage publishing.
- **No `thread_local`.** Plain `static` is correct — an ITS recv callback for
  a port dispatches only on the registering task — and libgcc's lazy TLS init
  has corrupted the FreeRTOS scheduler at boot.
- **Tick-deadline comparisons must be signed.** A deadline stamped inside the
  work of a 1 Hz pass can land just past the `now` that pass captured; an
  unsigned `TickType_t` subtraction underflows and the deadline fires
  immediately, every pass. Cast to `int32_t` before the `>= 0` test — the
  startup announce's `s_announce_due_tick` does.
- **Reset the build-tracking statics on every fresh open.** The list is drawn
  into a brand-new (empty) program layer each time the app is opened, but plain
  file statics survive the layer teardown. `g_listBuiltId` ("the list is already
  built for this identity — skip the rebuild") must be re-set to `-2` (and
  `g_listDirty` to `false`) at the top of `lxmfApp()`, alongside the `g_id`
  reset. Miss it and a reopen after the app is stopped/evicted (recents
  swipe-up) finds the guard still matching the identity, skips the initial
  populate, and shows an **empty conversation list until reboot** re-zeroes the
  static. Every widget handle is reset there already; the build guard is the one
  that also needs it.

## 14. Interop checklist (must stay true)

1. Payload tuple `[timestamp, title, content, fields]` — title before
   content (the upstream README is wrong).
2. Signature scope `dest||src||packed||SHA-256(dest||src||packed)` — the
   hash is signed alongside the data.
3. Destination hash is 16 bytes.
4. `src` = the sender's `lxmf.delivery` dest hash, not the identity hash.
5. The recipient stamp is payload element [4], appended after signing
   (`0x95` header inbound, rewritten to `0x94` to verify).
6. `transient_id ≠ message_id`.
7. The stamp workblock is 768 KB over a fixed 3000 HKDF rounds — do not
   change the round count.
8. bz2 in the Resource path is live — bzip2 1.0.8 is vendored in the µR
   component ([rns](../rns) §10, `Resource.cpp`), so a compressible inbound
   Resource decompresses and delivers, and outbound Resource payloads are
   compressed whenever that shrinks them (every Reticulum/NomadNet client
   speaks bz2 here).
