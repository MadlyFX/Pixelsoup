# Render Server identity: proposal

Status: implemented on 2026-11-27; see [As built](#as-built) for where the
implementation differs from the proposal and how the open questions were
settled. The rest of this note is the proposal as reviewed; current behavior
is described in `docs/operator-guide.md` (Run across two machines, Hardware
Map) and `docs/architecture.md`.

This note proposes keying render machines to the project by their Render
Server card instead of by a numeric node index, and separating three things
the current design mixes together: a wall exists in the project, a wall is in
use today, and a machine is healthy right now.

## Why this came up

A render node on a new machine faulted on 2026-11-25 with
`node session resume refused: protocol error 27 (peer reject 8)`. Reject 8 is
`NodeLeaseRejected`. The Director sends that one code for three different
causes and logs none of them, so neither the node log nor the editor said
which one it was:

1. its record of node indexes gives index 0 to a different machine ID;
2. that record could not be opened or read, so every node is refused;
3. another session still holds a lease for this machine ID: a run that just
   died, or a second PC with copied settings.

Causes 1 and 2 exist only because a machine's node index is stored in two
places that can disagree. Cause 3 can also fault a node that restarts quickly,
because the node gives up after 15 s of rejections
(`lease_rejection_timeout`) and the Director takes up to 15 s (5 s heartbeat
plus 10 s response timeout) to drop a dead session.

The question behind the proposal was whether nodes need indexes at all, and
how any replacement copes with walls that are only sometimes built, such as
small movable LED walls for reflections or light.

## How it works today

There are three identities:

| Identity | What it is | Where it lives |
| --- | --- | --- |
| Machine ID | Random 128-bit ID generated once per render machine. Used for the session lease. | Render machine preferences (`render_machine_node_id`), sent as `--node-id` |
| Node index | Which output slot in the show a render process fills. | Render machine preferences (or assigned by the editor), the editor's assignment record, and the Render Server card |
| Address and name | How to reach the machine. Found by discovery, never saved into the project except a card's manual address. | Discovery answers, card `address` |

The node index is used for:

- **Finding the card.** A render process is launched with `--node-index=N`
  and finds its card with `render_server_for_node(map, N)`
  (`apps/server/output_deployment.cpp`). Only cabled cards count.
- **The lease check.** At hello the Director calls
  `NodeIndexAssignments::assign(machine_id, N)`
  (`engine/net/src/resume_session.cpp`). The record lives beside the WAL as
  `<wal>.nodes-<show id>.bin` (`apps/server/main.cpp`), outside the project.
- **The control port.** The agent listens on 47840 + N, which is where the
  Hardware Map looks for node N (`lifecycle_endpoint_for`).
- **Cluster state.** The frame barrier, sync status, renderer lockstep and
  asset cohort are all looked up by node index
  (`engine/net/src/director_frame_barrier.cpp`,
  `apps/server/director_show_loop.cpp`).
- **Main node** and explicit scene slices (`scene::SliceBinding`).

Cards already have a stable identity: each Render Server card is a document
node (`HardwareDevice::node`), and output bindings point at a card by that ID
(`HardwareOutputBinding::render_server`). The Feed Map field named
`node_index` on `OutputMap` is actually the logical output window that a
binding's `feed_index` selects, not the process index.

What happens to a wall that is not used:

- **Parked.** A card with no cable and no output binding is parked
  (`render_server_active`). It is never launched and never holds Program or
  the asset cohort. Parking a wall for the day therefore means removing its
  cables in the map and redrawing them later.
- **Cabled but machine down.** The card still counts as a cluster member. A
  member with no report keeps renderer lockstep unsatisfied and fails the
  asset cohort closed (`core::AssetCohort::observe`), so the Program gate and
  new asset sets hold until the machine returns or its cables are removed.
  Failing closed is deliberate: a missing wall must not be hidden.

## Proposal

### 1. The card is the identity

A Render Server card gains one authored field: the machine ID bound to it.
Dragging a discovered machine onto a card binds it, which is how a card is
created from a discovered machine today. Dragging a different machine onto
the same card swaps it. The card's feed mapping, cables, output bindings and
surface calibration do not change.

The render machine stops carrying a node index. Its settings keep the machine
ID, the editor address (or `auto`) and the password.

Address and control port come from discovery, matched by machine ID. A manual
address and port stay on the card for machines on another subnet, where
discovery does not reach.

### 2. In use is a separate, authored switch

Each card gains an **In use** switch, on by default. A card that is switched
off keeps its cables, bindings and mapping, and behaves as a parked card does
today: never launched, never a cluster member, never holds Program or the
asset cohort, and its machine can be powered down or used elsewhere.

This is an authored choice about the show, so it is replicated and part of
the hardware digest. It is not health and is never set automatically.

Parked (no cables) stays as it is, for cards that have not been wired yet.

### 3. Health stays transient

A card that is in use but whose machine is missing, faulted or late shows
that on the card and in Output Monitor, with the reason. The cluster keeps
failing closed, as today. The change is that the operator can release the
hold with one action: **Take out of show** on the failed card switches In use
off. That action is an ordinary undoable edit, so the decision is visible and
reversible, and the system never lowers what the show draws on its own.

When the machine comes back, it rejoins the same card. If the card was taken
out, the operator switches it back on.

### 4. The Director tells the node which card it is

The node's hello carries its machine ID and no index. The Director looks up
the card bound to that machine ID in the sealed document and answers:

- **Assigned:** the card's document ID, plus a session slot number the
  Director chooses for its runtime arrays (frame barrier, sync status).
  The slot never appears in the document.
- **Standby:** no card is bound to this machine, or its card is switched
  off. The session is not refused and the node does not fault. The machine
  shows "Standing by" in the render machine window and under Detected on
  network.

The node then finds its card by document ID instead of by
`render_server_for_node`.

The lease stays keyed by machine ID. A second machine claiming the same ID
(copied settings) gets a specific refusal that says so.

### 5. What goes away

- `NodeIndexAssignments` and the `<wal>.nodes-<show id>.bin` record.
- The node index field in the render machine settings, the enrollment step
  in `render_machine_window.cpp`, and the "That node index belongs to another
  machine" error.
- `--node-index` for render processes launched by an agent. A command-line
  launch with no card (the demo scripts) keeps an explicit way to choose its
  output window.
- The control port rule of 47840 + node index, except as the default for a
  manual address.
- The single `NodeLeaseRejected` code for three causes. Each remaining refusal
  gets its own reject code and a Director log line.

## How the cases play out

| Situation | What the operator does | What the system does |
| --- | --- | --- |
| Reflection wall not built today | Switches its card's In use off before the show. | Not launched, not a cluster member. The others play normally. Its mapping waits on the card. |
| Wall rebuilt the next day | Switches In use back on. | Launches its machine and adds it back to the cluster. |
| Machine fails mid-show | Nothing, or **Take out of show** to release the hold. | The card shows the failure. The cluster holds until the machine returns or the card is switched off. |
| Spare swapped in for a dead machine | Drags the spare onto the card. | Same mapping, new machine. No index to match. |
| Small wall driven by whichever spare is free | Drags that day's machine onto the wall's card. | The previous machine goes to standby. |
| Machine with no card powered on | Nothing. | Stands by. No fault, no restart loop. |
| Settings copied to a second PC | Gives the copy a new machine ID. | The copy is refused with a "same machine ID" reason. |

## What this does not solve

- **A wall rebuilt in a different shape.** Its calibration is wrong under any
  identity scheme. It needs recalibrating in the Feed Map, or a separate saved
  surface per layout.
- **Content made for the full set of walls.** Reflections or light from a
  wall that is off disappear. That is a creative decision, but it should be
  visible in the editor (see open question 2).

## Open questions

1. **Existing projects.** Existing cards have a node index and no machine ID.
   Per the repository guide, no compatibility layer is proposed: such a card
   shows "No machine. Drag one here." and the operator binds each one once.
   A temporary rule that binds by matching the old index would remove that
   step, at the cost of keeping the index for a release.
2. **Named setups.** A saved set of In use switches ("With reflection walls",
   "Without") would make a recurring configuration one choice instead of
   several. It could come later on top of the per-card switch.
3. **Standby process.** Whether a standby machine keeps the render process
   stopped (less load, slower to bring in) or running and idle (faster to
   bring in, holds GPU memory).
4. **Main node.** It stays an authored card choice. If the main node's card
   is switched off, the Timeline should fall back to the editor's own
   playhead rather than pick another card.
5. **Scene slices.** `scene::SliceBinding` is keyed by node index for the
   explicit demo slices. It should be keyed by card or by feed, whichever the
   demos actually need.

## Smaller fixes that stand on their own

These help with the original fault whether or not the proposal goes ahead:

- Log the cause of every session refusal on the Director, and split
  `NodeLeaseRejected` into distinct reject codes.
- Make the node's `lease_rejection_timeout` longer than the Director's
  heartbeat interval plus response timeout, so a quick restart after an
  unclean disconnect waits for the old lease to clear instead of faulting.

## Testing

The repository guide asks for observable properties with independent
expectations. The tests this would need:

- A machine bound to a card is assigned that card's document ID; an unbound
  or switched-off machine is put on standby, not refused.
- Switching a card off removes it from renderer lockstep and the asset cohort,
  and the hardware digest changes.
- Take out of show is one undoable edit.
- Rebinding a card to a different machine leaves its output bindings and feed
  mapping byte-identical.
- Two sessions with the same machine ID: the second is refused with its own
  reject code.
- A restart after an unclean disconnect reconnects without faulting.

Areas touched: `area-session`, `area-output`, `area-editor`, `area-server`.

## As built

Everything in [Proposal](#proposal) and both [smaller fixes](#smaller-fixes-that-stand-on-their-own)
is in, with these differences:

- **The output slot stays on the card.** The card keeps its internal
  `node_index`, chosen once when the card is placed (`next_free_node_index`),
  never shown and never edited; the welcome carries it to the node. A slot
  chosen by the Director at run time would have to exist before the machine
  connects, since a cabled card with no machine must still hold the cluster,
  and stay stable across Director restarts. Keeping it on the card meets both
  and is still one record: the machine side has no index any more.
- **Standby is a refusal code, not a live session.** A machine with no card in
  use gets `RejectCode::NodeStandby` at hello, before any lease is taken, and
  asks again every 2 s without counting towards a fault. A standby node keeps
  its render process running but opens no windows (open question 3).
- **Mid-show changes restart the render process.** The Director looks the
  machine up again on every heartbeat and ends the session when its card or
  slot changed; the node exits with a rejoin status (75) that its agent turns
  into an immediate restart, and the new process stands by or opens the new
  card's outputs. The agent sees that exit when its status is next polled:
  at once in the render-machine window, which polls continuously; a
  command-line agent depends on Output Monitor's polling.
- **Manual address default port.** A manual address uses the project's base
  control port, or `ADDRESS:PORT` / `[IPV6]:PORT`; it is no longer offset by
  the slot, because the operator never sees the slot. Render machines listen
  on 47840 by default.
- **Command-line launches.** `--node-index` on a node becomes a requested
  output window, honoured only when no card is bound to the machine and no
  card in use owns that slot. `--lifecycle-node-index` on a command-line agent
  only chooses the child's `--node-index`; every agent's listener answers for
  whatever slot the Director's card has.
- **Lease timeout.** The node waits 30 s for a held lease (Director: 5 s
  heartbeat + 10 s response).

Open questions:

1. Existing projects: no compatibility rule. An existing card has no machine
   and reads "No machine | drag one here"; a cabled one holds the cluster until
   a machine is bound or it is switched out of use. Render machines set up
   before this change keep their stored machine ID if they have one; one with
   none opens its setup form and gets one on save. The retired node-index
   preference is skipped when read.
2. Named setups: not built.
3. Standby process: running and idle (see above).
4. Main node: unchanged; a card out of use is not active, so the Timeline falls
   back to the editor's playhead.
5. Scene slices: still keyed by slot, which is now a stable per-card number.

The render-machine window shows the machine ID and "Standing by". The render
process writes its last answer from the Director (`connecting`, `standby` or
`assigned`) to `<log name>.state` beside its log when it changes, and the
window shows "Standing by" while that file says `standby` and the process is
running. The editor shows it under Detected on network.
