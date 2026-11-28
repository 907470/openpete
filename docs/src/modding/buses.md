# Buses and service tables

Api 13 gives mods two ways to work with each other:

- A [bus](glossary.md#bus) carries messages. Every mod that attaches a
  handler to a bus receives the messages sent on it, in a fixed order,
  synchronously, inside the sender's tick.
- A [service table](glossary.md#service-table) is a block of function
  pointers one mod exports and other mods call directly, from any thread
  the provider allows.

Both name a mod by its [mod key](glossary.md#mod-key). The entries carry
`@since api 13`; a mod that also runs on an older engine checks
`api->api_version < 13` before calling them. Full contracts:
[API reference](reference/api.md#buses).

## Buses

A bus name is a name, a `/` and a major version: `"roster/1"`. The major
is a decimal number of 1 or more with no leading zero, and the whole name
is at most 96 bytes. The first `bus_attach` that names a bus creates it.
No mod owns a bus, and no manifest `deps` entry is needed to use one.
Another major of the same name is another bus; a mod that speaks two
majors attaches to both, and minor versions and capability bits go in the
message.

| Entry | Does | Legal from |
|---|---|---|
| `bus_attach(self, bus, fn, user)` | attaches the mod's handler; a second attach to the same bus replaces `fn` and `user` in place | the entry point (boot or hot reload) only |
| `bus_call(self, cpu, bus, msg_addr, size)` | runs every enabled handler of the bus in walk order, the caller's own included, until one stops the walk | an override, a bus handler reached from one, a toggle hook |
| `bus_call_to(self, cpu, bus, key, msg_addr, size)` | runs the one handler of the mod whose key is `key` | as `bus_call` |
| `bus_members(self, bus, out, cap)` | lists the attached, enabled mods of a bus in walk order | any thread |
| `mod_key(self)` | the caller's own key | any thread |
| `mod_info(self, key, out)` | the id of the mod a key names, enabled or not | any thread |

A handler receives the sender's `CPUState`, the sender record `from`
(filled by the engine from the sender's `self`, so a sender cannot forge
it), the message address and size, and the `user` pointer it was attached
with:

``` c
static int on_msg(openpete_mod_t* self, CPUState* cpu,
                  const openpete_mod_bus_sender_t* from,
                  uint32_t msg_addr, uint32_t size, void* user);
```

`from->id` is a string interned for the process. It is host memory: keep
it in host statics or logs, never in guest memory or the
[arena](glossary.md#arena). `from->key` is safe to store anywhere.

### Walk order

A bus walks its handlers in the mod entry sequence, newest entry first.
Each time a mod enters, its handlers go to the front of every bus it
attaches to:

- At boot, mods enter in enabled-list order, a mod's `deps` before it, so
  the mod listed later in `enabled.txt` runs first.
- A mod first enabled during the session enters then and runs first on its
  buses until a restart.
- A hot-reloaded mod enters again and moves to the front.
- Toggling a mod off and on does not move it.

A disabled mod's handler is skipped by every walk and by `bus_call_to`,
and the mod drops out of `bus_members`; it keeps its position for when it
is enabled again.

The Mods tab of the [dev overlay](glossary.md#dev-overlay) lists, under
each mod, every bus it is attached to as **bus <name>: handler i of n**
(its walk position and the member count) and every service it exports as
**exports <name>/<major> (<size> bytes): provider i of n**.

### Results

A handler returns `OP_BUS_PASS` (0) to let the walk continue or a positive
value to stop it. `bus_call` returns:

| Value | Meaning |
|---|---|
| a positive value | the first handler that stopped the walk returned it |
| `OP_BUS_PASS` (0) | every handler ran and passed |
| `OP_BUS_NONE` (-3) | no enabled handler is attached (a misspelt bus name included) |
| `OP_BUS_DEPTH` (-4) | the nesting limit was reached; no handler ran |
| -1 | refused: a context, a range, a name or a mod the entry does not accept |

A handler that returns a negative value is read as `OP_BUS_PASS`, and the
engine logs it once per mod and bus.

A protocol whose own status codes use 0 for success does not return its
status from a handler: `return status;` with a status of 0 continues the
walk. The handler writes the status into the message and returns 1.

The caller's own handler is part of the walk at its walk position, and
sees `from->key == api->mod_key(self)`, so it can skip its own messages. A
caller whose own handler is attached and enabled therefore never receives
`OP_BUS_NONE` from `bus_call`: with no other answerer it receives
`OP_BUS_PASS`. In the caller's own toggle-off hook its handler is already
disabled, and `OP_BUS_NONE` can come back.

### Directed calls

`bus_call_to` returns the handler's value (`OP_BUS_PASS` for a pass), or
`OP_BUS_NONE` for any key that is not attached and enabled on that bus
now: unloaded, disabled, attached only to another major, never attached,
or key 0. "Peer gone" is that one result; the protocol decides whether it
clears its stored key. The caller's own key runs the caller's own handler.

### Probing other majors

`bus_members` on another major of the same name tells "a peer speaks
another major" from "no peer". It reads a membership snapshot the engine
publishes after every entry, toggle and reload, so it works from present
hooks, UI sections and the mod's own threads. A member may still decline a
message for its own reasons: a protocol that needs a leader elects it from
a walk, not from this list. `out[0].struct_size` is the record size the
caller was built with and sets the stride; `NULL` with `cap` 0 returns the
count alone.

### Discovery

Each member runs its own gather walk: the caller clears a roster in its
arena block and sends it, every participating handler appends its own key
and passes, and when `bus_call` returns the caller holds every
participant. A member that has opted out passes without appending. The
caller's own handler is in the walk, so the caller appears in its own
roster unless it opted out. N members cost N walks of N handlers per tick.
Example: [A gather walk](#a-gather-walk-with-an-opt-out).

## Mod keys

A mod key is the 32-bit FNV-1a hash of the mod's manifest id, the id's
bytes without the terminating NUL, offset basis 2166136261, prime
16777619. The SDK header computes it as `openpete_mod_key_of(id)`, so a
mod computes a peer's key from the peer's id; `api->mod_key(self)` returns
the caller's own. The value is the same in every process and build, so a
protocol stores a peer's key in its arena where it would otherwise store
the peer's arena address.

Key 0 is never a mod's key: a protocol stores 0 for "no peer".

The loader checks every mod it discovers, enabled or not, once, before any
mod enters, and marks a mod keyless when its key is 0, when its key equals
another discovered mod's (both mods of the pair are marked and both ids
are logged), or when its id is 64 bytes or longer. A keyless mod whose
manifest pins `api = 13` or later is refused at load. A keyless mod pinned
lower, or with no pin, loads as before; its bus entries and `svc_export`
return -1, `svc_get` returns NULL, `svc_list` returns 0 and `mod_key`
returns 0.

A hot reload whose manifest changes the id or the `api` pin is refused
before the running copy's shutdown hook runs, and the running copy keeps
everything it registered. A restart applies the change.

## Messages live in guest memory

A message is the guest range `[msg_addr, msg_addr + size)`. It must be one
contiguous host view of guest memory, as an arena block from
`api->guest_alloc` is; the kernel area below physical 0x10000 is refused.
`size` 0 is allowed, for a query answered by the return value alone, and
there is no size cap below the range check.

Allocate the message once at entry in the sender's arena. Arena bytes are
timeline state, so a savestate, rewind or runahead rollback taken in the
middle of an exchange restores the message and any reply in it. A host
pointer is never a message.

The engine reads only the range and never writes it. A handler reaches the
bytes through `api->guest(msg_addr)` and writes its reply there.

An arena address stays valid guest memory for the whole process: the arena
never frees, and a reloaded mod's i-th allocation with the same size,
alignment and flags is served the same address with its bytes intact. The
bytes are the owning mod's contract. When a reloaded mod's i-th call asks
for a different shape, it gets a fresh block and the old row of the
allocation ledger is marked superseded: the old address stays mapped, but
its owner no longer writes it, so a peer that kept the address reads stale
bytes, and a savestate written against the superseded row is refused.

## Around each handler

The engine saves the sender's registers that a guest callee may legally
leave changed, and restores them when the handler returns:

- `at`, `v0`-`v1`, `a0`-`a3`, `t0`-`t9`, `hi`, `lo`, `sp`, and all 64 GTE
  data and control registers are saved before and restored after.
- `sp` is lowered by a 64-byte reserve, 8-aligned, before the handler
  runs. A handler that calls a game function with five or more arguments
  writes the stack arguments at `sp + 16`, inside the reserve.
- `s0`-`s8`, `gp` and `ra` are preserved by the guest calling convention
  of whatever the handler calls. cop0 is not saved.

A sender therefore makes no copy of its `CPUState` around a send: the
register arguments, GTE state and stack arguments the sender's own
`base()` and the game code above it rely on are unchanged when `bus_call`
returns. A sender that keeps a copy from an older carrier still works.

Inside a handler `api->call` runs a game function and that function's
override chain, as from an override. `api->base()` does nothing and logs
one line: a handler has no chain to continue.

## Reentry and nesting

A handler may call any bus, including the one it is handling. The engine
does not refuse reentry on a protocol's behalf, and a mod's own reentry
guard (a `handling` counter) keeps working.

Nesting counts `bus_call` and `bus_call_to` calls in progress, not
handlers walked, so a bus of any member count costs one level. Eight
nested bus calls run; the ninth returns `OP_BUS_DEPTH` without entering a
handler and is logged once per mod and bus. Overrides and bus handlers
share one dispatch stack of 32 frames; when it is full, `bus_call` returns
`OP_BUS_DEPTH`.

## Where bus calls are legal

`bus_call` and `bus_call_to` run on the [sim thread](glossary.md#sim-thread)
from:

- an override body, and a bus handler reached from one;
- a toggle hook, which receives a `CPUState`.

They return -1, with one log line per mod and cause, from:

- the entry point, the hot-reload entry and the shutdown hook;
- present hooks: the number of presents per tick depends on the machine,
  so a send from one would change gameplay state a machine-dependent
  number of times;
- material refine callbacks;
- UI section bodies, [host hooks](glossary.md#host-hook) and threads the
  mod starts;
- save-record callbacks;
- a toggle hook reached from one of the above.

`bus_attach` and `svc_export` are legal in the entry point only.
`bus_members`, `mod_key`, `mod_info`, `svc_get` and `svc_list` are legal
from any thread.

A mod whose manifest declares `sim_mutative = false` is refused
`bus_attach`, `bus_call` and `bus_call_to`: a handler can write a reply
into a peer's arena or stop a walk, which changes gameplay state.

## Toggles, reloads and timelines

When a mod is toggled, the engine flips its enabled state, publishes the
new membership, then runs its toggle hook. A toggle-off hook may send (to
release a lease, for example); the walk leaves out the toggled mod's own
handler. A toggle-on hook's sends include it.

A hot reload runs the old copy's shutdown hook, removes its handlers and
exports with its other registrations, then runs the new copy's entry,
which attaches and exports again at the front of the walk. A mod disabled
when reloaded is published disabled. The engine never unloads a mod's
shared object, so code pointers taken from an old copy stay mapped.

A handler's `api->call` can reach game code that waits for the next VBL;
the tick boundary, where toggles and reloads apply, then runs before the
call returns. The walk that is suspended this way skips a later handler
whose mod was disabled, reloaded or shut down meanwhile, never enters a
handler after its owner's shutdown hook ran, and does not visit a handler
attached by a mod that entered meanwhile. A hot reload of a mod whose own
override or bus handler is parked this way waits
([Toggling and reload](code.md#toggling-and-reload)).

Bus handlers run on every tick the game runs: committed ticks, runahead
speculation and rewind replay. They follow the rules overrides follow:
state that must survive a timeline change lives in the arena, and host
statics hold only caches and values derived from guest state. A protocol's
generation counter and stored peer keys belong in the arena, so a
savestate loaded in a new process with the same mods in the same order
continues the exchange without discovering again. The savestate modset tag
records the mutative mods and the order they entered; a file savestate
whose tag differs from the session is refused with `MODSET MISMATCH (mods)`
or `MODSET MISMATCH (order)`.

## Service tables

A provider defines a versioned struct of function pointers in a header it
publishes, and exports one instance at entry:

| Entry | Does | Legal from |
|---|---|---|
| `svc_export(self, name, major, table, size)` | copies `size` bytes into a block the engine owns and never frees; a second export of the same name and major replaces the copy in place | the entry point only; refused for a keyless mod |
| `svc_get(self, provider_key, name, major, min_size)` | the provider's copy, or NULL | any thread |
| `svc_list(self, name, major, keys_out, cap)` | the keys of every enabled provider, newest entry first | any thread |

The name is 1 to 95 bytes and the major 1 or more; another major is
another service. `svc_get` returns NULL when the provider is not loaded,
is disabled, exported no such name or major, or exported fewer than
`min_size` bytes, and for `provider_key` 0 and a keyless caller. A table
grows by appending members within a major: a consumer that needs a newer
member asks for a larger `min_size` and gets NULL from an older provider.
A lookup is one hash probe of the published snapshot, so a consumer may
look up on every use. At entry `svc_get` returns a table only from a
provider that has entered, which a `deps` entry on the provider
guarantees.

A consumer that uses every provider of an interface calls `svc_list` once
and `svc_get` per key.

### Threads

The engine does not mediate or time service calls: a consumer calls the
provider's functions directly. Which threads may call which functions, and
with what synchronization, is the provider's contract, stated in its
header.

### Retiring a table

A hot reload runs the old copy's shutdown hook, removes its exports, then
runs the new copy's entry. `svc_get` and `svc_list` return the old copy
until its exports are removed and never after. The table copy and the
code it points into stay mapped for the process, but the old copy's state
ends at its shutdown hook, and a consumer that loaded a pointer before the
reload can still call it. The provider gates every function:

- each function increments an in-flight count, then reads a live flag; if
  the flag is clear it decrements the count and returns the provider's
  retired code;
- each function decrements the count when it returns;
- the shutdown hook clears the live flag, waits for the in-flight count to
  reach 0, then stops its workers and frees its state. A toggle-off clears
  the live flag without waiting; a toggle-on sets it.

With sequentially consistent atomics a call either sees the cleared flag
or is counted before the hook reads the count, so no admitted call is
running when the state is freed. A service function runs no game code
(`api->call`, `base()`) and returns promptly, handing long work to the
provider's own worker, which the shutdown hook stops between units of
work. The shutdown hook's 500 ms budget ([Shutdown](code.md#shutdown))
covers the drain. A consumer that receives the retired code calls
`svc_get` again and retries once.

### Return values and runahead

A service call from tick context is a host effect the engine cannot roll
back, so a consumer that makes one declares `runahead = "host-fx"` and a
matching `state` ([Manifest](manifest.md)). A value a service function
returns into tick context (a status, a size) is a function of its
arguments and of guest or arena state only, so that a runahead tick, a
rewind replay and a loaded savestate see the value the first playthrough
saw.

A request that changes gameplay goes over a bus instead: the consumer
writes it into its arena and sends it with `bus_call_to`, and the provider
queues it in its own arena and writes receipts there
([example](#a-gameplay-request-with-busy-and-receipts)). Request, queue and
receipt then roll back together. A provider that turns submissions from
other threads into gameplay changes leaves `runahead` undeclared, so
runahead stays off while it is enabled, and numbers those submissions from
a host counter and an instance id, never from guest or arena state.

## Examples

The examples store the api pointer at entry:

``` c
static const openpete_mod_api_t* api;

int openpete_mod_entry(const openpete_mod_api_t* a, openpete_mod_t* self) {
    api = a;
    /* ... */
    return 0;
}
```

### A query with one answerer

The answerer:

``` c
typedef struct { uint32_t admit; } hover_query_t;   /* guest layout */

static int on_hover_query(openpete_mod_t* self, CPUState* cpu,
                          const openpete_mod_bus_sender_t* from,
                          uint32_t msg_addr, uint32_t size, void* user) {
    if (size < sizeof(hover_query_t)) return OP_BUS_PASS;
    hover_query_t* q = api->guest(msg_addr);
    q->admit = hover_allowed_now(cpu) ? 1u : 0u;
    return 1;                                       /* answered: stop the walk */
}

/* at entry */
api->bus_attach(self, "hover-query/1", on_hover_query, NULL);
```

The asker allocates the message at entry and sends from an override:

``` c
static uint32_t       s_query_addr;   /* guest address: the same in every process */
static hover_query_t* s_query;        /* host view of the same block */

/* at entry */
s_query_addr = api->guest_alloc(self, sizeof(hover_query_t), 4, 0,
                                (void**)&s_query);

static int may_hover(openpete_mod_t* self, CPUState* cpu) {
    s_query->admit = 1;                             /* default */
    int rc = api->bus_call(self, cpu, "hover-query/1",
                           s_query_addr, sizeof(hover_query_t));
    if (rc > 0) return (int)s_query->admit;        /* an answerer stopped the walk */
    return 1;                                       /* OP_BUS_NONE or OP_BUS_PASS: default */
}
```

### A gather walk with an opt-out

``` c
#define ROSTER_MAX 16
typedef struct {
    uint32_t count;
    struct { uint32_t key; uint32_t abilities; } entry[ROSTER_MAX];
} roster_t;                                         /* guest layout, in the caller's arena */

typedef struct {
    uint32_t opted_out;                             /* this mod's own choice */
    uint32_t leader_key;
    uint32_t generation;                            /* the protocol's own generation */
    uint32_t roster_addr;
} my_state_t;                                       /* in this mod's arena */

static my_state_t* st;                              /* host view, set at entry */

static int on_roster(openpete_mod_t* self, CPUState* cpu,
                     const openpete_mod_bus_sender_t* from,
                     uint32_t msg_addr, uint32_t size, void* user) {
    if (st->opted_out || size < sizeof(roster_t)) return OP_BUS_PASS;
    roster_t* r = api->guest(msg_addr);
    if (r->count < ROSTER_MAX) {
        r->entry[r->count].key       = api->mod_key(self);
        r->entry[r->count].abilities = MY_ABILITIES;
        r->count++;
    }
    return OP_BUS_PASS;                             /* let every member append */
}

/* once per tick, from an override */
static void discover(openpete_mod_t* self, CPUState* cpu) {
    roster_t* r = api->guest(st->roster_addr);
    r->count = 0;
    api->bus_call(self, cpu, "roster/1", st->roster_addr, sizeof(roster_t));
    uint32_t leader = r->count ? r->entry[r->count - 1].key : 0u;
    if (leader != st->leader_key) {
        st->leader_key = leader;
        st->generation++;
    }
}
```

The leader is the last appender, so it changes only when the leader leaves
or is hot reloaded; a first enable puts the new mod at the front of the
walk and leaves the last appender in place.

### A directed request

The protocol's status codes use 0 for success, so the handler returns 1
and leaves the status in the message.

``` c
enum { DUEL_OK = 0, DUEL_BUSY = 1 };
enum { DUEL_OP_CHALLENGE = 1 };
typedef struct { uint32_t op, arg, status; } duel_msg_t;   /* guest layout */

static int on_duel(openpete_mod_t* self, CPUState* cpu,
                   const openpete_mod_bus_sender_t* from,
                   uint32_t msg_addr, uint32_t size, void* user) {
    if (size < sizeof(duel_msg_t)) return OP_BUS_PASS;
    duel_msg_t* m = api->guest(msg_addr);
    m->status = handle_duel_op(cpu, from->key, m->op, m->arg);
    return 1;                                       /* handled; the status is in the message */
}

static void challenge(openpete_mod_t* self, CPUState* cpu) {
    if (st->peer_key == 0) return;                  /* key 0: no peer */
    duel_msg_t* m = api->guest(st->msg_addr);
    m->op  = DUEL_OP_CHALLENGE;
    m->arg = 3;
    int rc = api->bus_call_to(self, cpu, "duel/1", st->peer_key,
                              st->msg_addr, sizeof(duel_msg_t));
    if (rc == OP_BUS_NONE) {
        st->peer_key = 0;                           /* unloaded, disabled or never attached */
        return;
    }
    if (rc > 0 && m->status == DUEL_OK) start_duel(cpu);
}
```

A peer of a known id is addressed before any exchange with
`st->peer_key = openpete_mod_key_of("duel-partner");`.

### A gameplay request with busy and receipts

The provider queues requests in its arena and answers on the bus; the
consumer keeps its request and the receipt it read in its own arena.

``` c
enum { SHOP_SUBMIT = 1, SHOP_RECEIPT = 2 };
enum { SHOP_ACCEPTED = 1, SHOP_BUSY, SHOP_REFUSED, SHOP_PENDING, SHOP_DONE, SHOP_UNKNOWN };
typedef struct { uint32_t op, serial, item, status; } shop_msg_t;   /* guest layout */

/* provider: queue and receipts in the provider's arena */
#define SHOP_Q 8
typedef struct { uint32_t from_key, serial, item, done; } shop_entry_t;
typedef struct { uint32_t count; shop_entry_t q[SHOP_Q]; } shop_state_t;
static shop_state_t* shop;                          /* host view of the arena block */

static int on_shop(openpete_mod_t* self, CPUState* cpu,
                   const openpete_mod_bus_sender_t* from,
                   uint32_t msg_addr, uint32_t size, void* user) {
    if (size < sizeof(shop_msg_t)) return 1;
    shop_msg_t* m = api->guest(msg_addr);
    if (m->op == SHOP_SUBMIT) {
        if (shop->count == SHOP_Q)      { m->status = SHOP_BUSY;    return 1; }
        if (!shop_item_valid(m->item))  { m->status = SHOP_REFUSED; return 1; }
        shop_entry_t* e = &shop->q[shop->count++];
        e->from_key = from->key;
        e->serial   = m->serial;
        e->item     = m->item;
        e->done     = 0;
        m->status = SHOP_ACCEPTED;
    } else if (m->op == SHOP_RECEIPT) {
        m->status = SHOP_UNKNOWN;
        for (uint32_t i = 0; i < shop->count; i++)
            if (shop->q[i].from_key == from->key && shop->q[i].serial == m->serial)
                m->status = shop->q[i].done ? SHOP_DONE : SHOP_PENDING;
    }
    return 1;                                       /* handled; the status is in the message */
}
/* The provider's own tick override applies queued items, sets done, and
 * drops entries whose receipt the consumer has read. */

/* consumer: request, serial and pending state in the consumer's arena */
typedef struct { shop_msg_t msg; uint32_t next_serial, pending_serial; } buyer_t;
static buyer_t* b;                                  /* host view */
static uint32_t b_addr;                             /* its guest address */

static int shop_send(openpete_mod_t* self, CPUState* cpu, uint32_t op,
                     uint32_t serial, uint32_t item) {
    b->msg.op     = op;
    b->msg.serial = serial;
    b->msg.item   = item;
    b->msg.status = 0;
    return api->bus_call_to(self, cpu, "shop/1", openpete_mod_key_of("shop"),
                            b_addr, sizeof(shop_msg_t));
}

static void try_buy(openpete_mod_t* self, CPUState* cpu, uint32_t item) {
    if (b->pending_serial) return;                  /* one request at a time */
    int rc = shop_send(self, cpu, SHOP_SUBMIT, b->next_serial + 1, item);
    if (rc < 0 || b->msg.status != SHOP_ACCEPTED)
        return;                                     /* absent, busy or refused: nothing pending */
    b->next_serial    = b->msg.serial;              /* a serial is spent only on acceptance */
    b->pending_serial = b->msg.serial;
}

static void check_receipt(openpete_mod_t* self, CPUState* cpu) {
    if (!b->pending_serial) return;
    int rc = shop_send(self, cpu, SHOP_RECEIPT, b->pending_serial, 0);
    if (rc == OP_BUS_NONE || b->msg.status == SHOP_UNKNOWN)
        b->pending_serial = 0;                      /* provider gone or reloaded: request lost */
    else if (b->msg.status == SHOP_DONE)
        b->pending_serial = 0;                      /* applied in this timeline */
}
```

Every byte that decides the outcome is arena state. A rewind to before the
purchase rolls the consumer's serial and the provider's queue back
together; the replayed tick sends the same serial to a queue that no
longer holds it, and the provider accepts it once.

### A service table with an admission gate

``` c
/* gift_api.h, published by the provider */
enum { GIFT_OK = 0, GIFT_BUSY = 1, GIFT_RETIRED = 2 };
typedef struct {
    uint32_t size;
    int (*submit)(uint32_t item);                   /* any thread */
} gift_api_v1;

/* provider */
#include <stdatomic.h>

static atomic_int  g_live;
static atomic_uint g_inflight;

static int enter(void) {
    atomic_fetch_add(&g_inflight, 1);
    if (atomic_load(&g_live)) return 1;
    atomic_fetch_sub(&g_inflight, 1);
    return 0;
}
static void leave(void) { atomic_fetch_sub(&g_inflight, 1); }

static int gift_submit(uint32_t item) {
    if (!enter()) return GIFT_RETIRED;
    int rc = queue_for_worker(item) ? GIFT_OK : GIFT_BUSY;
    leave();
    return rc;
}

static void gift_toggle(CPUState* cpu, int on) { atomic_store(&g_live, on); }

static void gift_shutdown(void) {
    atomic_store(&g_live, 0);
    while (atomic_load(&g_inflight)) yield_briefly();   /* drain admitted calls */
    stop_worker();
    free_state();
}

int openpete_mod_entry(const openpete_mod_api_t* a, openpete_mod_t* self) {
    static const gift_api_v1 table = { sizeof(gift_api_v1), gift_submit };
    api = a;
    atomic_store(&g_live, 1);
    api->register_toggle_hook(self, gift_toggle);
    api->register_shutdown_hook(self, gift_shutdown);
    return api->svc_export(self, "gift", 1, &table, sizeof table);
}
```

A consumer on any thread looks the table up and, on a retired answer,
looks it up once more:

``` c
static int order_gift(openpete_mod_t* self, uint32_t item) {
    for (int attempt = 0; attempt < 2; attempt++) {
        const gift_api_v1* g = api->svc_get(self, openpete_mod_key_of("gift"),
                                            "gift", 1, sizeof(gift_api_v1));
        if (!g) return -1;                          /* unloaded, disabled or too old */
        int rc = g->submit(item);
        if (rc != GIFT_RETIRED) return rc;
    }
    return GIFT_RETIRED;
}
```
