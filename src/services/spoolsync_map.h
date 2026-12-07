#pragma once

#include <ArduinoJson.h>
#include <stddef.h>
#include <stdint.h>

// ============================================================
//  SPOOLSYNC, TRANSLATED
//
//  What turns a SpoolSync answer into the Spoolman shape the rest of the
//  firmware reads, and a tag the scale carries into the spellings SpoolSync
//  may hold it under. No request is made here and nothing but ArduinoJson is
//  needed, so the rules can be run against recorded answers on a PC.
//
//  The weights are the part to get right. SpoolSync stores gross weights -
//  currentWeight_g and initialWeight_g are filament and empty spool
//  together - and subtracts
//
//      coreWeight_g ?? filamentType.spoolWeight_g ?? 200
//
//  wherever it shows what is left. Spoolman's remaining_weight and
//  initial_weight are net, so the same subtraction happens here on the way
//  in, and the writes add it back (services/spoolsync_api.cpp).
// ============================================================

// What SpoolSync subtracts when a spool and its type name no empty weight.
#define SPOOLSYNC_DEFAULT_TARE_G  200.0f

// The empty spool a SpoolSync spool is weighed against, by SpoolSync's own
// rule above.
float ssSpoolTare(JsonObjectConst spool);

// One spool, SpoolSync to Spoolman. False, with dst left empty, when the
// spool's id cannot be given a number (services/spoolsync_ids.h): such a
// spool could be shown but never written to.
//
//   id                    the scale's number for spoolId
//   remaining_weight      currentWeight_g - tare, not below 0
//   initial_weight        initialWeight_g - tare, not below 0
//   spool_weight          coreWeight_g, only when the spool has its own
//   archived              archivedAt is set
//   registered            createdAt
//   location              the first storage location's name
//   comment               notes
//   extra.tag             nfcTagId
//   last_used, extra.last_weighed   not here: the adapter adds them from the
//                         weight history on a single read (spoolsync_api.cpp)
//   extra.last_dried      the day in a "[last_dried:YYYY-MM-DD]" marker in notes
//   extra.drying          the text in a "[drying:...]" marker in notes
//   filament.id           the scale's number for filamentTypeId
//   filament.name         name and colour, "Matte PLA Light Blue"
//   filament.material, .color_hex (no "#"), .diameter, .density
//   filament.weight       netWeight_g, else the spool's own net weight
//   filament.spool_weight filamentType.spoolWeight_g
//   filament.vendor.name  brand; the id stays 0, SpoolSync keeps no vendor
bool ssMapSpool(JsonObjectConst src, JsonObject dst);

// SpoolSync keeps no drying date and no free field on a spool or a type, so
// the two things the scale knows about drying live in the spool's notes, in
// the markers it already writes into a BamBuddy note (services/dried_marker.h
// reads the date's). The rest of the notes is the user's and stays.
#define SS_DRIED_MARKER   "[last_dried:"
#define SS_DRYING_MARKER  "[drying:"

// The text of a "[drying:55 °C, 8 h]" marker. False when notes hold none.
bool ssDryingFromNotes(const char* notes, char* out, size_t out_size);

// The ArduinoJson filter for one spool, naming what ssMapSpool() reads. A
// spool comes with its holder, its printer and every location's own record;
// none of that is kept.
void ssSpoolFilter(JsonObject one);

// The spellings a tag may be on file under, most likely first. SpoolSync
// compares nfcTagId character for character and stores it in lower case:
//
//   a chip UID (4, 7, 8 or 10 bytes)   "04:a1:b2:c3:d4:e5:f6", the form its
//                                      own readers and a phone write, then
//                                      "04a1b2c3d4e5f6"
//   anything else (a Bambu tray uuid)  plain lower case hex
//
// `chip` is the tag's second identity, the UID of the chip itself where
// `tag` is something read out of its contents; null or the same as `tag`
// when there is none. Returns how many were written, at most SS_TAG_FORMS.
#define SS_TAG_FORMS     4
#define SS_TAG_FORM_LEN  48
uint8_t ssTagForms(const char* tag, const char* chip,
                   char out[SS_TAG_FORMS][SS_TAG_FORM_LEN]);

// The one spelling a link writes: the first ssTagForms() gives for `tag`.
void ssTagForStore(const char* tag, char* out, size_t out_size);

// "#RRGGBB" or "RRGGBB" (longer forms cut) to "RRGGBB"; empty for anything
// that is no colour.
void ssHex6(const char* in, char out[7]);
