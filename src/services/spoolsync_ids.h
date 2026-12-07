#pragma once

#include <stddef.h>
#include <stdint.h>

// ============================================================
//  SPOOLSYNC IDS
//
//  SpoolSync names a spool and a filament type by a UUID. The firmware
//  carries `int spool_id` and `int filament_id` everywhere, in the screens,
//  the caches and the label queue, and that type stays what it is: this
//  table stands between the two.
//
//  A UUID gets a small positive number the first time it is seen - in a
//  list, a single read, a tag lookup, the answer to a create - and every
//  request turns the number back into the UUID it stands for.
//
//  Not a hash. A collision would write one spool's weight onto another, so
//  a number with no entry fails the request rather than guessing.
//
//  The numbers live for one session and one server. Nothing in the firmware
//  keeps a spool id across a restart, and the table starts over by itself
//  when it is asked about another address (ssIdsBind()), which is also what
//  a backend switch amounts to. The numbers go on counting from where they
//  were, so one from before the change names nothing after it.
//  Held in PSRAM, allocated on first use.
// ============================================================

// "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx" and its terminator.
#define SPOOLSYNC_UUID_LEN 37

enum SsIdKind : uint8_t {
  SS_ID_SPOOL = 0,
  SS_ID_TYPE,       // a filament type
  SS_ID_KINDS
};

// Room per kind. SPOOL_CACHE_MAX is 1000 spools; archived ones seen in a
// list count too, hence the margin.
#define SS_IDS_SPOOLS_MAX  2000
#define SS_IDS_TYPES_MAX   1000

// The table belongs to one server. A different address than the one it was
// filled for empties it; the same one is a no-op. Called by every request of
// the adapter before it touches an id.
void ssIdsBind(const char* base_url);

// The number for a UUID, assigned now when it is new. 0 for a string that is
// no UUID, and for a table that is full - the caller then leaves the spool
// out rather than showing one that cannot be written to.
int ssIdFor(SsIdKind kind, const char* uuid);

// The UUID behind a number, in lower case. False, with out empty, for a
// number this session never handed out.
bool ssUuidFor(SsIdKind kind, int id, char* out, size_t out_size);

// How many numbers are handed out, for the log.
int ssIdCount(SsIdKind kind);

// Empties the table.
void ssIdsForget();
