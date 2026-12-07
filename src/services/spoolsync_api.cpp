#include "spoolsync_api.h"
#include "services/backend_http.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <string.h>
#include <strings.h>

#include "hardware/sd_logger.h"
#include "services/spoolsync_http.h"
#include "services/spoolsync_map.h"
#include "services/time_service.h"

// A 200 whose body is not what SpoolSync sends: a page of its web interface
// for a path that is off by a folder, or a proxy's login form. ArduinoJson's
// filter skips such a body without an error, so each read asks for the one
// key that proves the answer. Reported like an answer that would not parse.
#define SS_NOT_SPOOLSYNC  (-2)

// Spools per request. SpoolSync allows 200; a spool arrives with its type,
// its holder and its locations, about 1.1 kB each, so 100 keeps one answer
// near what FilaMan's paged read already handles.
#define SS_PAGE_ROWS   100
// SPOOL_CACHE_MAX is 1000 spools; past this the list is cut and says so.
#define SS_MAX_PAGES   12

// How far back the weight history is read for the two dates of a spool, and
// how long that read may take: it rides along with a scan, and a spool on a
// printer's own scale collects an entry for every gram.
#define SS_HISTORY_DAYS        365
#define SS_HISTORY_TIMEOUT_MS  3000

static bool s_list_partial = false;

// ------------------------------------------------------------
//  READING
// ------------------------------------------------------------

int spoolsyncGetHealthCode(const SsServer& at, uint32_t timeout_ms) {
  if (!at.base || strlen(at.base) <= 7) return -1;   // longer than "http://"

  // Step one, no credentials: /health sits outside /api/v1 and answers
  // without touching the database. Its body is read as well: SpoolSync's web
  // interface answers any path it does not know with its own page and 200,
  // and so does many a proxy, so the code alone does not say "SpoolSync".
  char url[200];
  snprintf(url, sizeof(url), "%s/health", at.base);
  {
    JsonDocument health;
    const int code = ssGetJson(url, nullptr, health, SsRead{ timeout_ms, nullptr, nullptr, nullptr });
    if (code != 200) return code;   // server not there, or not SpoolSync
    if (strcmp(health["status"] | "", "ok") != 0) {
      logSDf("SpoolSync: %s answered, but not as SpoolSync does", url);
      return SS_NOT_SPOOLSYNC;
    }
  }

  // Step two: does the token get us in, and may it read spools? 401 for a
  // wrong token, 403 for one without spools:view, which the connection test
  // reports as a credential problem rather than an unreachable server.
  snprintf(url, sizeof(url), "%s" SS_API "/spools?pageSize=1", at.base);
  JsonDocument filter;
  filter["total"] = true;
  JsonDocument doc;
  const int code = ssGetJson(url, at.key, doc, SsRead{ timeout_ms, nullptr, &filter, nullptr });
  if (code == 200 && !doc["total"].is<int>()) return SS_NOT_SPOOLSYNC;
  return code;
}

bool spoolsyncGetVersion(const char* base_url, char* out_version, size_t out_size,
                         uint32_t timeout_ms) {
  if (!out_version || out_size == 0) return false;
  out_version[0] = '\0';
  if (!base_url || strlen(base_url) <= 7) return false;

  // Public, and outside /api/v1 like /health.
  char url[200];
  snprintf(url, sizeof(url), "%s/api/version", base_url);
  JsonDocument doc;
  if (ssGetJson(url, nullptr, doc, SsRead{ timeout_ms, nullptr, nullptr, nullptr }) != 200) return false;

  const char* v = doc["version"] | "";
  if (!v[0]) return false;
  strncpy(out_version, v, out_size - 1);
  out_version[out_size - 1] = '\0';
  return true;
}

// A reading somebody took by putting the spool on a scale: this one, or a
// SpoolSync holder ("scale" is what update-weight records unnamed).
static bool sourceIsWeighing(const char* source) {
  return strcmp(source, SPOOLSYNC_WEIGHT_SOURCE) == 0 || strcmp(source, "scale") == 0;
}

// An entry by hand in SpoolSync's interface, which says nothing about the
// spool having been used: created, corrected, refilled.
static bool sourceIsBookkeeping(const char* source) {
  return strcmp(source, "manual") == 0 || strcmp(source, "ingest") == 0 ||
         strcmp(source, "refill") == 0;
}

// SpoolSync's spool carries no date of use. Its weight history does: every
// reading with its source and time. Out of it come the two dates the main
// screen shows, under the names the lookup already reads for BamBuddy -
//
//   extra.last_weighed  the newest reading from a scale
//   last_used           the newest one a printer booked ("print_complete",
//                       "prusa-connect", whatever an integration calls itself)
//
// A second request, paid on a scan and a single read, never per row of a
// list. A failure leaves both dates out and is no failure of the read.
static void addHistoryDates(const SsServer& at, int spool_id, JsonObject spool,
                            uint32_t timeout_ms) {
  char suffix[32];
  snprintf(suffix, sizeof(suffix), "/history?days=%d", SS_HISTORY_DAYS);
  char url[240];
  if (!ssSpoolUrl(at, spool_id, suffix, url, sizeof(url))) return;

  JsonDocument filter;
  JsonObject one = filter.to<JsonArray>().add<JsonObject>();
  one["source"] = true;
  one["recordedAt"] = true;

  SsPsramAllocator alloc;
  JsonDocument doc(&alloc);
  if (timeout_ms > SS_HISTORY_TIMEOUT_MS) timeout_ms = SS_HISTORY_TIMEOUT_MS;
  if (ssGetJson(url, at.key, doc, SsRead{ timeout_ms, nullptr, &filter, nullptr }) != 200) return;

  // The newest of each kind. The times are ISO 8601 in UTC, which sort as
  // text, so the order the server sends them in does not matter.
  const char* weighed = nullptr;
  const char* used    = nullptr;
  for (JsonObjectConst e : doc.as<JsonArrayConst>()) {
    const char* source = e["source"] | "";
    const char* when   = e["recordedAt"] | (const char*)nullptr;
    if (!when || !when[0]) continue;
    if (sourceIsWeighing(source)) {
      if (!weighed || strcmp(when, weighed) > 0) weighed = when;
    } else if (!sourceIsBookkeeping(source)) {
      if (!used || strcmp(when, used) > 0) used = when;
    }
  }
  if (weighed) spool["extra"]["last_weighed"] = weighed;
  if (used)    spool["last_used"] = used;
}

int spoolsyncGetSpoolJson(const SsServer& at, int spool_id, JsonDocument& doc,
                          uint32_t timeout_ms, DeserializationError* out_err) {
  if (!ssReady(at) || spool_id <= 0) return -1;

  JsonDocument raw;
  int code = ssGetSpoolRaw(at, spool_id, raw, timeout_ms, out_err);
  if (code != 200) return code;

  JsonObject out = doc.to<JsonObject>();
  if (!ssMapSpool(raw.as<JsonObjectConst>(), out)) return -2;
  addHistoryDates(at, spool_id, out, timeout_ms);
  return 200;
}

bool spoolsyncLastListPartial() { return s_list_partial; }

// One page of the list, mapped onto the end of `dst`. The server's total in
// *total, how many rows the page had in *rows, how many of them found no
// room in the id table in *skipped.
struct ListPage {
  int    total;
  int    rows;
  int    skipped;
  size_t progress;   // bytes read so far, across pages
};

static int readListPage(const SsServer& at, const String& url, JsonArray dst,
                        const SsRead& how, ListPage* page) {
  SsPsramAllocator alloc;
  JsonDocument raw(&alloc);
  const int code = ssGetJson(url.c_str(), at.key, raw, how);
  if (code != 200) return code;

  if (!raw["total"].is<int>()) {
    logSDf("SpoolSync: %s answered 200 without a spool list", url.c_str());
    return SS_NOT_SPOOLSYNC;
  }
  JsonArrayConst items = raw["items"].as<JsonArrayConst>();
  page->rows = (int)items.size();
  if (page->total < 0) page->total = raw["total"] | page->rows;

  for (JsonVariantConst v : items) {
    // No number for it - the table is full: a spool that could be shown and
    // never written to is left out. Asked before a row is added for it.
    if (ssIdFor(SS_ID_SPOOL, v["spoolId"] | "") <= 0) {
      page->skipped++;
      continue;
    }
    ssMapSpool(v.as<JsonObjectConst>(), dst.add<JsonObject>());
  }
  return 200;
}

int spoolsyncGetSpoolListJson(const SsServer& at, SsListScope scope, JsonDocument& doc,
                              uint32_t timeout_ms, DeserializationError* out_err) {
  if (out_err) *out_err = DeserializationError::Ok;
  s_list_partial = false;
  if (!ssReady(at)) return -1;

  doc.clear();
  JsonArray dst = doc.to<JsonArray>();

  JsonDocument filter;
  filter["total"] = true;
  ssSpoolFilter(filter["items"].to<JsonArray>().add<JsonObject>());

  ListPage page = { -1, 0, 0, 0 };
  int page_no = 1;
  int fetched = 0;

  // timeout_ms covers the whole call, not each page: a 20 second timeout
  // over ten pages could otherwise hold the loop for minutes.
  const uint32_t started_ms = millis();

  while (true) {
    // Oldest first with the id as SpoolSync's own tie break, so a spool
    // added while the pages are read lands on the last one instead of
    // pushing every later spool one row down and one of them out of sight.
    String url = String(at.base) + SS_API "/spools?page=" + page_no
               + "&pageSize=" + SS_PAGE_ROWS
               + "&includeSpent=true&sortBy=createdAt&sortOrder=asc";
    if (scope == SS_LIST_ARCHIVED)    url += "&archived=true";
    else if (scope == SS_LIST_ACTIVE) url += "&archived=false";

    const uint32_t elapsed = millis() - started_ms;
    if (elapsed >= timeout_ms) {
      logSDf("SpoolSync: spool list timed out after %d of %d spools", fetched, page.total);
      s_list_partial = true;
      break;   // keep what was fetched, the caller sees a shorter list
    }

    const int code = readListPage(at, url, dst,
                                  SsRead{ timeout_ms - elapsed, out_err, &filter, &page.progress },
                                  &page);
    if (code != 200) {
      // The first page failing is a failed list. A later one running into
      // what was left of the time is a list that stopped early: kept.
      if (fetched > 0 && code < 0) {
        logSDf("SpoolSync: page %d failed (%d) after %d of %d spools", page_no, code,
               fetched, page.total);
        s_list_partial = true;
        break;
      }
      doc.clear();
      return code;
    }
    fetched += page.rows;

    if (page.rows == 0) break;
    if (page.total >= 0 && fetched >= page.total) break;
    if (page_no >= SS_MAX_PAGES) {
      logSDf("SpoolSync: stopped after %d pages, %d of %d spools fetched",
             page_no, fetched, page.total);
      s_list_partial = true;
      break;
    }
    page_no++;
  }

  if (page.skipped) {
    logSDf("SpoolSync: %d spool(s) left out, the id table is full", page.skipped);
    s_list_partial = true;
  }
  if (page_no > 1) logSDf("SpoolSync: fetched %d spools over %d pages", fetched, page_no);
  return 200;
}

// The spools that are not archived, newest first, one row: the count and a
// witness for the inventory stamp from a single small answer.
static int activeHead(const SsServer& at, int* out_count, int* out_witness_id,
                      uint32_t timeout_ms) {
  char url[240];
  snprintf(url, sizeof(url),
           "%s" SS_API "/spools?pageSize=1&archived=false&includeSpent=true"
           "&sortBy=createdAt&sortOrder=desc", at.base);

  JsonDocument filter;
  filter["total"] = true;
  filter["items"][0]["spoolId"] = true;

  JsonDocument doc;
  const int code = ssGetJson(url, at.key, doc, SsRead{ timeout_ms, nullptr, &filter, nullptr });
  if (code != 200) return code;
  if (!doc["total"].is<int>()) return SS_NOT_SPOOLSYNC;

  if (out_count) *out_count = doc["total"] | -1;
  if (out_witness_id) *out_witness_id = ssIdFor(SS_ID_SPOOL, doc["items"][0]["spoolId"] | "");
  return 200;
}

int spoolsyncCountActiveSpools(const SsServer& at, uint32_t timeout_ms) {
  if (!ssReady(at)) return -1;
  int count = -1;
  // -1 like the other backends: the caller shows a count, and an HTTP code
  // from a token without spools:view would read as "403 spools".
  if (activeHead(at, &count, nullptr, timeout_ms) != 200) return -1;
  return count;
}

int spoolsyncInventoryStamp(const SsServer& at, int* out_count, int* out_witness_id,
                            uint32_t timeout_ms) {
  if (!ssReady(at)) return -1;
  return activeHead(at, out_count, out_witness_id, timeout_ms);
}

// The spool holding one spelling of a tag, as SpoolSync sends it. 404 when
// nobody does.
static int getByNfc(const SsServer& at, const char* form, JsonDocument& raw,
                    uint32_t timeout_ms, DeserializationError* out_err) {
  char enc[SS_TAG_FORM_LEN * 3];
  ssPathEncode(form, enc, sizeof(enc));
  char url[320];
  snprintf(url, sizeof(url), "%s" SS_API "/spools/by-nfc/%s", at.base, enc);
  JsonDocument filter;
  ssSpoolFilter(filter.to<JsonObject>());
  return ssGetJson(url, at.key, raw, SsRead{ timeout_ms, out_err, &filter, nullptr });
}

int spoolsyncFindSpoolByTag(const SsServer& at, const SsTagQuery& tag, JsonDocument& doc,
                            uint32_t timeout_ms, DeserializationError* out_err) {
  doc.to<JsonArray>();
  if (!ssReady(at) || !tag.tag || !tag.tag[0]) return -1;

  char forms[SS_TAG_FORMS][SS_TAG_FORM_LEN];
  const uint8_t n = ssTagForms(tag.tag, tag.chip, forms);
  if (n == 0) return -1;

  for (uint8_t i = 0; i < n; i++) {
    JsonDocument raw;
    const int code = getByNfc(at, forms[i], raw, timeout_ms, out_err);
    if (code == 404) continue;      // not under this spelling
    if (code != 200) return code;

    JsonDocument spool;
    JsonObject mapped = spool.to<JsonObject>();
    if (!ssMapSpool(raw.as<JsonObjectConst>(), mapped)) return -2;
    addHistoryDates(at, mapped["id"] | 0, mapped, timeout_ms);
    if (i > 0) logSDf("SpoolSync: tag found under its spelling %d, '%s'", (int)i + 1, forms[i]);
    doc.to<JsonArray>().add(spool);
    return 200;
  }
  return 200;   // a clean answer, and nobody holds the tag
}

// Every storage location, id and name alone: the list comes with each
// location's spools and their filament types, which nothing here reads.
static int getLocationsRaw(const SsServer& at, JsonDocument& raw, uint32_t timeout_ms,
                           DeserializationError* out_err) {
  char url[200];
  snprintf(url, sizeof(url), "%s" SS_API "/storage-locations", at.base);
  JsonDocument filter;
  JsonObject one = filter.to<JsonArray>().add<JsonObject>();
  one["storageLocationId"] = true;
  one["name"] = true;
  return ssGetJson(url, at.key, raw, SsRead{ timeout_ms, out_err, &filter, nullptr });
}

int spoolsyncGetLocationsJson(const SsServer& at, JsonDocument& doc, uint32_t timeout_ms,
                              DeserializationError* out_err) {
  if (!ssReady(at)) return -1;

  JsonDocument raw;
  int code = getLocationsRaw(at, raw, timeout_ms, out_err);
  if (code != 200) return code;
  if (!raw.is<JsonArrayConst>()) return SS_NOT_SPOOLSYNC;

  // Spoolman answers with a plain array of name strings.
  JsonArray out = doc.to<JsonArray>();
  for (JsonVariantConst v : raw.as<JsonArrayConst>()) {
    const char* name = v["name"] | "";
    if (name[0]) out.add(name);
  }
  return 200;
}

// ------------------------------------------------------------
//  WRITING
// ------------------------------------------------------------

// PUT update-weight with a reading, the scale named as its source. What the
// answer says of the spool's status and empty spool lands in `answer`.
static int putReading(const SsServer& at, int spool_id, float gross_g, JsonDocument* answer,
                      uint32_t timeout_ms) {
  char url[220];
  if (!ssSpoolUrl(at, spool_id, "/update-weight", url, sizeof(url))) return -1;

  JsonDocument body;
  body["weight_g"] = ssRoundGrams(gross_g);
  body["source"]   = SPOOLSYNC_WEIGHT_SOURCE;
  String out;
  serializeJson(body, out);

  JsonDocument filter;
  filter["status"] = true;
  filter["coreWeight_g"] = true;
  filter["filamentType"]["spoolWeight_g"] = true;
  return ssSendJson("PUT", url, at, out, SsWrite{ timeout_ms, answer, answer ? &filter : nullptr });
}

int spoolsyncUpdateWeight(const SsServer& at, int spool_id, float gross_g, uint32_t timeout_ms) {
  if (!ssReady(at) || spool_id <= 0) return -1;
  if (gross_g < 0.0f) gross_g = 0.0f;

  JsonDocument answer;
  int code = putReading(at, spool_id, gross_g, &answer, timeout_ms);
  if (code != 200) return code;

  // SpoolSync marks a spool SPENT when a reading leaves nothing on it, and
  // leaves it SPENT when a later reading does: that half is a button in its
  // interface. A spool that weighs more than its empty spool is not spent,
  // so the mark is taken off again. The weight is on file either way, hence
  // a failure here stays a log line.
  if (strcmp(answer["status"] | "", "SPENT") == 0 &&
      ssRoundGrams(gross_g) > ssSpoolTare(answer.as<JsonObjectConst>())) {
    char url[220];
    if (ssSpoolUrl(at, spool_id, "/mark-spent", url, sizeof(url))) {
      const int mc = ssSendJson("POST", url, at, "{\"spent\":false}",
                                SsWrite{ timeout_ms, nullptr, nullptr });
      logSDf("SpoolSync: spool %d weighs %.0f g, no longer spent, HTTP %d",
             spool_id, gross_g, mc);
    }
  }
  return 200;
}

int spoolsyncPatchInitialWeight(const SsServer& at, int spool_id, float net_g,
                                uint32_t timeout_ms) {
  if (!ssReady(at) || spool_id <= 0) return -1;

  // Both weights are gross, so the empty spool is read off the server first:
  // the same number the mapping subtracts on the way back. Without it
  // nothing is written, a net value in a gross field would read back short.
  JsonDocument raw;
  int code = ssGetSpoolRaw(at, spool_id, raw, timeout_ms);
  if (code != 200) return code;
  const float gross = ssRoundGrams(net_g + ssSpoolTare(raw.as<JsonObjectConst>()));

  // Both fields, like the other backends: writing only the initial weight
  // leaves the old rest in place, and the spool reads as full on the device
  // and as half empty on the server until the next scan.
  JsonDocument body;
  body["initialWeight_g"] = gross;
  body["currentWeight_g"] = gross;
  code = ssPutSpool(at, spool_id, body, timeout_ms);
  if (code != 200) return code;
  // A spool SpoolSync had marked SPENT stays so through a plain update. The
  // same weight once more as a reading takes the mark off (and is the entry
  // in the history that says the scale set it).
  return spoolsyncUpdateWeight(at, spool_id, gross, timeout_ms);
}

int spoolsyncPatchCoreWeight(const SsServer& at, int spool_id, float tare_g,
                             uint32_t timeout_ms) {
  if (!ssReady(at) || spool_id <= 0) return -1;
  JsonDocument body;
  body["coreWeight_g"] = ssRoundGrams(tare_g);
  return ssPutSpool(at, spool_id, body, timeout_ms);
}

int spoolsyncPatchTypeSpoolWeight(const SsServer& at, int filament_id, float tare_g,
                                  uint32_t timeout_ms) {
  if (!ssReady(at) || filament_id <= 0) return -1;

  char type_uuid[SPOOLSYNC_UUID_LEN];
  if (!ssUuidFor(SS_ID_TYPE, filament_id, type_uuid, sizeof(type_uuid))) {
    logSDf("SpoolSync: filament id %d is not one of this session's, nothing sent", filament_id);
    return -1;
  }

  // Any spool of the type will do as the handle, archived and spent ones
  // included; the type is what gets written.
  char url[260];
  snprintf(url, sizeof(url), "%s" SS_API "/spools?filamentTypeId=%s&pageSize=1&includeSpent=true",
           at.base, type_uuid);
  JsonDocument filter;
  filter["items"][0]["spoolId"] = true;
  filter["items"][0]["filamentTypeId"] = true;
  JsonDocument doc;
  int code = ssGetJson(url, at.key, doc, SsRead{ timeout_ms, nullptr, &filter, nullptr });
  if (code != 200) return code;
  const char* handle = doc["items"][0]["spoolId"] | "";
  // Checked rather than trusted: a server that ignored the filter would hand
  // over some other spool, and its type would get this weight.
  if (strcasecmp(doc["items"][0]["filamentTypeId"] | "", type_uuid) != 0) handle = "";
  if (!handle[0]) {
    logSDf("SpoolSync: no spool of filament %d to write its empty spool through", filament_id);
    return 404;
  }

  snprintf(url, sizeof(url), "%s" SS_API "/spools/%s", at.base, handle);
  JsonDocument body;
  body["filamentTypeSpoolWeight_g"] = ssRoundGrams(tare_g);
  String out;
  serializeJson(body, out);
  return ssSendJson("PUT", url, at, out, SsWrite{ timeout_ms, nullptr, nullptr });
}

static int postLink(const SsServer& at, int spool_id, const char* stored, uint32_t timeout_ms) {
  char url[220];
  if (!ssSpoolUrl(at, spool_id, "/link-nfc", url, sizeof(url))) return -1;
  JsonDocument body;
  body["nfcTagId"] = stored;
  // A plain tag as far as SpoolSync is concerned: the scale links by the
  // identifier alone and writes no OpenPrintTag data.
  body["nfcTagFormat"] = "NFC";
  String out;
  serializeJson(body, out);
  return ssSendJson("POST", url, at, out, SsWrite{ timeout_ms, nullptr, nullptr });
}

int spoolsyncLinkTag(const SsServer& at, int spool_id, const char* tag, const SsNote* note,
                     uint32_t timeout_ms) {
  const bool wants_note = note && note->text && note->size;
  if (wants_note) note->text[0] = '\0';
  if (!ssReady(at) || spool_id <= 0 || !tag || !tag[0]) return -1;

  char stored[SS_TAG_FORM_LEN];
  ssTagForStore(tag, stored, sizeof(stored));
  if (!stored[0]) return -1;

  int code = postLink(at, spool_id, stored, timeout_ms);
  if (code != 409) return code;

  // nfcTagId is unique, so 409 means another spool holds this tag. The tag
  // is on the reader with the spool the user picked, which settles whose it
  // is: it is taken off the other one, as on FilaMan, and linked again.
  JsonDocument raw;
  const int fc = getByNfc(at, stored, raw, timeout_ms, nullptr);
  const int holder = (fc == 200) ? ssIdFor(SS_ID_SPOOL, raw["spoolId"] | "") : 0;
  if (holder <= 0 || holder == spool_id) {
    // Refused over the instance id SpoolSync derives from a chip's UID
    // (another spool carries it explicitly), or the holder went away in
    // between: nothing here can free it.
    logSDf("SpoolSync: tag '%s' refused with 409 and no holder found (HTTP %d)", stored, fc);
    return 409;
  }
  const int uc = spoolsyncUnlinkTag(at, holder, timeout_ms);
  if (uc != 200) {
    logSDf("SpoolSync: could not free tag from spool %d, HTTP %d", holder, uc);
    return uc;
  }
  logSDf("SpoolSync: tag '%s' taken off spool %d for spool %d", stored, holder, spool_id);
  code = postLink(at, spool_id, stored, timeout_ms);
  if (code == 200 && wants_note) {
    snprintf(note->text, note->size, "took the tag off spool %d", holder);
  } else if (code != 200) {
    logSDf("SpoolSync: tag '%s' is on no spool now, linking it failed with %d", stored, code);
  }
  return code;
}

int spoolsyncUnlinkTag(const SsServer& at, int spool_id, uint32_t timeout_ms) {
  if (!ssReady(at) || spool_id <= 0) return -1;
  // link-nfc can only write. A null through the ordinary update clears the
  // tag and, with it, the instance id and format SpoolSync derived from it.
  JsonDocument body;
  body["nfcTagId"] = nullptr;
  return ssPutSpool(at, spool_id, body, timeout_ms);
}

int spoolsyncPatchSpoolLocation(const SsServer& at, int spool_id, const char* location_name,
                                uint32_t timeout_ms) {
  if (!ssReady(at) || spool_id <= 0) return -1;

  // Through the spool's own update, which replaces its locations with the
  // one named. associate-location only ever adds, and a spool moved twice
  // would sit in both places.
  JsonDocument body;
  if (!location_name || !location_name[0]) {
    body["storageLocationId"] = nullptr;   // out of every location
    return ssPutSpool(at, spool_id, body, timeout_ms);
  }

  // SpoolSync links by id. Resolved on every write rather than cached: a
  // spool is moved by hand, seldom, and a stale id would file it elsewhere.
  JsonDocument raw;
  int code = getLocationsRaw(at, raw, timeout_ms, nullptr);
  if (code != 200) return code;
  for (JsonVariantConst v : raw.as<JsonArrayConst>()) {
    if (strcmp(v["name"] | "", location_name) != 0) continue;
    body["storageLocationId"] = v["storageLocationId"] | "";
    return ssPutSpool(at, spool_id, body, timeout_ms);
  }
  logSDf("SpoolSync: no storage location named '%s'", location_name);
  return 404;
}

int spoolsyncArchiveSpool(const SsServer& at, int spool_id, uint32_t timeout_ms) {
  if (!ssReady(at) || spool_id <= 0) return -1;

  // Archived is a date in SpoolSync, and the server takes it from the
  // client. nowIsoUtc() holds a placeholder until the clock is set, which
  // must never reach a server.
  char now_iso[32] = "";
  if (!nowIsoUtc(now_iso, sizeof(now_iso))) {
    logSDf("SpoolSync: spool %d not archived, the clock is not set", spool_id);
    return -1;
  }

  // The empty spool, read before anything is written: what the weight is
  // set to below.
  JsonDocument raw;
  int code = ssGetSpoolRaw(at, spool_id, raw, timeout_ms);
  if (code != 200) return code;
  const float tare = ssSpoolTare(raw.as<JsonObjectConst>());

  JsonDocument body;
  body["archivedAt"] = now_iso;
  code = ssPutSpool(at, spool_id, body, timeout_ms);
  if (code != 200) return code;

  // The scale archives a spool as empty, and every other backend sets what
  // is left to 0 when it does. Here that is a reading of the empty spool
  // alone, which SpoolSync answers by marking the spool SPENT. Archived is
  // archived either way, so a failure of this half stays a log line.
  const int wc = putReading(at, spool_id, tare, nullptr, timeout_ms);
  if (wc != 200) {
    logSDf("SpoolSync: spool %d archived, its weight not set to empty (HTTP %d)", spool_id, wc);
  }
  return 200;
}

int spoolsyncReactivateSpool(const SsServer& at, int spool_id, float gross_g,
                             uint32_t timeout_ms) {
  if (!ssReady(at) || spool_id <= 0) return -1;
  JsonDocument body;
  body["archivedAt"] = nullptr;   // SpoolSync clears reason and note with it
  int code = ssPutSpool(at, spool_id, body, timeout_ms);
  if (code != 200) return code;
  // The weight follows, and takes a SPENT mark off on the way.
  return spoolsyncUpdateWeight(at, spool_id, gross_g, timeout_ms);
}

// Puts "<open><value>]" into the spool's notes, in place of a marker that
// begins with `open` when there is one. Read first: the notes belong to the
// user and may hold anything, and a failed read is no reason to overwrite
// them - the rule FilaMan's custom fields and BamBuddy's note follow too.
static int patchNoteMarker(const SsServer& at, int spool_id, const char* open,
                           const char* value, uint32_t timeout_ms) {
  char url[200];
  if (!ssSpoolUrl(at, spool_id, "", url, sizeof(url))) return -1;

  JsonDocument filter;
  filter["notes"] = true;
  filter["spoolId"] = true;
  JsonDocument cur;
  int code = ssGetJson(url, at.key, cur, SsRead{ timeout_ms, nullptr, &filter, nullptr });
  // An answer that is no spool has no notes to read, which is not the same
  // as a spool whose notes are empty.
  if (code == 200 && !cur["spoolId"].is<const char*>()) code = SS_NOT_SPOOLSYNC;
  if (code != 200) {
    logSDf("SpoolSync: notes not read (HTTP %d), %s not written", code, open);
    return (code < 0) ? code : -2;
  }

  String notes(cur["notes"] | "");
  const String marker = String(open) + value + "]";
  const int at_pos = notes.indexOf(open);
  // Only a marker that closes is the scale's to replace. One that does not
  // is somebody's text that happens to begin like it, and stays.
  const int end = at_pos >= 0 ? notes.indexOf(']', at_pos) : -1;
  if (end >= 0) {
    notes = notes.substring(0, at_pos) + marker + notes.substring(end + 1);
  } else {
    if (notes.length()) notes += " ";
    notes += marker;
  }
  notes.trim();

  JsonDocument body;
  body["notes"] = notes;
  return ssPutSpool(at, spool_id, body, timeout_ms);
}

int spoolsyncPatchDriedNote(const SsServer& at, int spool_id, const char* iso_datetime,
                            uint32_t timeout_ms) {
  if (!ssReady(at) || spool_id <= 0 || !iso_datetime || strlen(iso_datetime) < 10) return -1;
  // The marker holds a bare date with no zone, so it has to be the local
  // day: slicing the UTC instant would put a drying just after midnight on
  // the day before.
  char day[11];
  isoDayLocal(iso_datetime, day, sizeof(day));
  return patchNoteMarker(at, spool_id, SS_DRIED_MARKER, day, timeout_ms);
}

int spoolsyncPatchDryingNote(const SsServer& at, int spool_id, const char* value,
                             uint32_t timeout_ms) {
  if (!ssReady(at) || spool_id <= 0 || !value || !value[0]) return -1;
  return patchNoteMarker(at, spool_id, SS_DRYING_MARKER, value, timeout_ms);
}

// ------------------------------------------------------------
//  IDS
// ------------------------------------------------------------

bool spoolsyncSpoolUuid(int spool_id, char* out, size_t out_size) {
  return ssUuidFor(SS_ID_SPOOL, spool_id, out, out_size);
}
