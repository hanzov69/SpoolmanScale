#pragma once

#include <ArduinoJson.h>
#include <stddef.h>
#include <stdint.h>

#include "services/spoolsync_ids.h"
#include "services/tag_create.h"

// ============================================================
//  SPOOLSYNC API
//
//  SpoolSync (github.com/Spool-Sync/SpoolSync-App) through its public REST
//  API under /api/v1, unchanged on its side. One more adapter behind
//  backend_api.h: every read comes back in Spoolman's JSON shape
//  (services/spoolsync_map.h), every call returns the HTTP status.
//
//  Access is an API token, "ss_" and 40 hex characters, created in
//  SpoolSync under Settings > API tokens and sent as a bearer. It carries
//  its own permissions; the scale needs
//
//      spools:view  spools:edit  spools:create
//      storage:view  filament_types:view
//
//  A missing one answers 403 on the call that needs it and nowhere else.
//
//  What differs from the other three, and is dealt with in here:
//
//  - Ids are UUIDs. The scale's int ids are numbers of its own for them
//    (services/spoolsync_ids.h), valid for this session and this server.
//  - Weights are gross: SpoolSync stores filament and empty spool together
//    and subtracts the empty spool itself. Reads subtract it, writes add it.
//  - One tag per spool, unique: linking a tag another spool holds takes it
//    off that spool first.
//  - No date of use on the spool: the two the main screen shows come out of
//    the spool's weight history.
//  - No drying date and no free field: the date and a tag's drying advice
//    are kept as markers in the spool's notes, as on BamBuddy.
//  - No vendor object, no extra fields, no AMS. Those calls answer
//    BACKEND_NOT_SUPPORTED in backend_api.cpp and never get here.
//
//  SpoolSync's own ESP32 device protocol (/esp32-devices, "dev_" tokens) is
//  not used: it reports raw channels to a holder, where this scale names the
//  spool it weighed.
//
//  Verified against SpoolSync aab0267 (02.12.2026) on 07.12.2026.
// ============================================================

// What update-weight records as the source of a reading, shown in the
// spool's weight history. SpoolSync takes ^[a-z][a-z0-9_-]{0,31}$.
#define SPOOLSYNC_WEIGHT_SOURCE  "spoolmanscale"

// Where SpoolSync is and what opens it: backendBaseUrl() and
// spoolsyncApiKey(), or a snapshot of the two for another task.
struct SsServer {
  const char* base;
  const char* key;
};

// --- reading -------------------------------------------------

// /health without the token, then one small authenticated read, so a wrong
// token answers 401 and a token without spools:view 403 instead of "up".
int  spoolsyncGetHealthCode(const SsServer& at, uint32_t timeout_ms);
bool spoolsyncGetVersion(const char* base_url, char* out_version, size_t out_size,
                         uint32_t timeout_ms);

// With the two dates out of the weight history, see the .cpp.
int  spoolsyncGetSpoolJson(const SsServer& at, int spool_id, JsonDocument& doc,
                           uint32_t timeout_ms, DeserializationError* out_err = nullptr);

// Which spools a list holds. SpoolSync filters on archived by itself.
enum SsListScope : uint8_t {
  SS_LIST_ACTIVE = 0,   // not archived
  SS_LIST_ALL,
  SS_LIST_ARCHIVED      // the archived alone
};

// Every spool of the scope, page by page (SpoolSync caps a page at 200).
// Spent spools are included: SPENT is SpoolSync's word for "weighed empty",
// and such a spool is still on a shelf, still carries its tag and is not
// archived. timeout_ms covers the whole call. A list that had to stop early
// is kept and spoolsyncLastListPartial() says so.
int  spoolsyncGetSpoolListJson(const SsServer& at, SsListScope scope, JsonDocument& doc,
                               uint32_t timeout_ms, DeserializationError* out_err = nullptr);
bool spoolsyncLastListPartial();

// Spools that are not archived, -1 when the server could not be asked.
int  spoolsyncCountActiveSpools(const SsServer& at, uint32_t timeout_ms);
// The same count and the newest spool's id, from one request of about a
// kilobyte (backendInventoryStamp()).
int  spoolsyncInventoryStamp(const SsServer& at, int* out_count, int* out_witness_id,
                             uint32_t timeout_ms);

// A tag as the scale carries it, and the UID of the chip itself where the
// tag is something read out of its contents (a Bambu tray uuid); null or
// the same pointer when there is no second identity.
struct SsTagQuery {
  const char* tag;
  const char* chip;
};

// The spool a tag is linked to, as a one element array; an empty array when
// no spool holds it. SpoolSync matches the stored spelling exactly, so each
// spelling the tag may be on file under is asked in turn (ssTagForms()),
// the chip's last. Returns 200 for a clean "nobody".
int  spoolsyncFindSpoolByTag(const SsServer& at, const SsTagQuery& tag, JsonDocument& doc,
                             uint32_t timeout_ms, DeserializationError* out_err = nullptr);

// Names of the storage locations, as a plain array of strings.
int  spoolsyncGetLocationsJson(const SsServer& at, JsonDocument& doc, uint32_t timeout_ms,
                               DeserializationError* out_err = nullptr);

// --- writing -------------------------------------------------

// The weight as the pad showed it, spool included. SpoolSync marks a spool
// SPENT by itself when nothing is left; a spool it had marked so that now
// weighs more than its empty spool is marked active again here, because
// SpoolSync does not do that half.
int  spoolsyncUpdateWeight(const SsServer& at, int spool_id, float gross_g, uint32_t timeout_ms);

// A full spool of `net_g` filament: both weights, as the other backends
// write it. Reads the spool first for the empty weight to add.
int  spoolsyncPatchInitialWeight(const SsServer& at, int spool_id, float net_g,
                                 uint32_t timeout_ms);

// The empty spool, on this spool alone (coreWeight_g).
int  spoolsyncPatchCoreWeight(const SsServer& at, int spool_id, float tare_g,
                              uint32_t timeout_ms);
// The empty spool of a filament type. Written through a spool of that type,
// which needs spools:edit only, where the type's own route would ask the
// token for filament_types:edit. 404 when no spool of the type exists.
int  spoolsyncPatchTypeSpoolWeight(const SsServer& at, int filament_id, float tare_g,
                                   uint32_t timeout_ms);

// Where a link says what else it did. May be null.
struct SsNote {
  char*  text;
  size_t size;
};

// Links a tag, in the spelling ssTagForStore() gives. A tag another spool
// holds is taken off that spool first; the note then says which.
int  spoolsyncLinkTag(const SsServer& at, int spool_id, const char* tag, const SsNote* note,
                      uint32_t timeout_ms);
int  spoolsyncUnlinkTag(const SsServer& at, int spool_id, uint32_t timeout_ms);

// By name, resolved to SpoolSync's id on the way out. Replaces whatever
// locations the spool was in; null or empty takes it out of all of them.
// 404 for a name SpoolSync has no location for.
int  spoolsyncPatchSpoolLocation(const SsServer& at, int spool_id, const char* location_name,
                                 uint32_t timeout_ms);

// archivedAt set to now, and the weight to the empty spool alone, as the
// scale archives a spool that is used up. Needs the clock: -1 while it is
// not set.
int  spoolsyncArchiveSpool(const SsServer& at, int spool_id, uint32_t timeout_ms);
// Unarchives, then records what is on the pad.
int  spoolsyncReactivateSpool(const SsServer& at, int spool_id, float gross_g,
                              uint32_t timeout_ms);

// The day a spool was last dried, and the drying its tag recommends, as
// markers in the spool's notes (services/spoolsync_map.h). The notes are read
// first and only the marker changes; a failed read writes nothing.
int  spoolsyncPatchDriedNote(const SsServer& at, int spool_id, const char* iso_datetime,
                             uint32_t timeout_ms);
int  spoolsyncPatchDryingNote(const SsServer& at, int spool_id, const char* value,
                              uint32_t timeout_ms);

// --- creating (spoolsync_create.cpp) -------------------------

// A copy of a spool: same filament type, the weights given. `initial_net`
// and `remaining_net` are filament alone; `spool_weight` is the empty spool
// the template is weighed against, and stays on the copy only where the
// template carries one of its own. `filament_id` is the fallback for a copy
// without a template spool.
struct SsSpoolCopy {
  int   template_spool_id;
  int   filament_id;
  float initial_net;
  float spool_weight;
  float remaining_net;
};
int  spoolsyncCreateSpool(const SsServer& at, const SsSpoolCopy& copy, int* out_spool_id,
                          uint32_t timeout_ms);

// Whether SpoolSync has the tag's filament type already (TFS_FOUND, with
// its empty spool) or will make it with the spool (TFS_CREATE_TAG).
void spoolsyncPlanTagFilament(const SsServer& at, const TagCreateInput& in,
                              TagFilamentPlan* plan);

// Filament alone, both of them.
struct SsNewSpoolWeights {
  int   label_net;       // what a full spool holds
  float remaining_net;   // what this one starts with
  // An empty spool picked for this one spool, 0 for none: it goes on the
  // spool and never on the filament type, whatever the plan found.
  int   chosen_tare_g;
};
// The spool, and its type where the plan found none: SpoolSync finds or
// creates that from brand, name, material and colour in the same request.
// A price is not kept - SpoolSync has none on a spool.
int  spoolsyncCreateFromTag(const SsServer& at, const TagCreateInput& in,
                            const TagFilamentPlan& plan, const SsNewSpoolWeights& weights,
                            int* out_spool_id);

// --- ids -----------------------------------------------------

// The UUID behind one of the scale's spool ids, for a link a person
// follows. False for an id this session never saw.
bool spoolsyncSpoolUuid(int spool_id, char* out, size_t out_size);
