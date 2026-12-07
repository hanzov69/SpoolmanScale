#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <stddef.h>
#include <stdint.h>

#include "services/spoolsync_api.h"

// ============================================================
//  SPOOLSYNC, THE REQUESTS
//
//  What spoolsync_api.cpp and spoolsync_create.cpp share to reach the
//  server: one GET and one write with SpoolSync's bearer, the address of a
//  spool by the scale's id, and the two reads and the one write nearly
//  every call is made of. Internal to the adapter; nothing outside it
//  includes this.
// ============================================================

#define SS_API  "/api/v1"

// ArduinoJson has to be told to use PSRAM.
struct SsPsramAllocator : ArduinoJson::Allocator {
  void* allocate(size_t size) override;
  void  deallocate(void* pointer) override;
  void* reallocate(void* ptr, size_t new_size) override;
};

// How a GET is read.
struct SsRead {
  uint32_t timeout_ms;
  DeserializationError* out_err;   // may be null
  JsonDocument* filter;            // may be null: everything is kept
  // The byte count of a paged read, carried from one request into the next
  // for the progress hook (services/http_progress.h). May be null.
  size_t* progress;
};

// What a write keeps of its answer. Every SpoolSync write answers with the
// whole spool; `out` null drops it.
struct SsWrite {
  uint32_t timeout_ms;
  JsonDocument* out;
  JsonDocument* filter;
};

// Longer than "http://", and the id table bound to this server
// (ssIdsBind()). Every entry point of the adapter starts here.
bool ssReady(const SsServer& at);

// Whole grams: a load cell has no meaningful accuracy below one.
float ssRoundGrams(float g);

// A tag's colons, and whatever else a value might hold, for a path segment
// or a query value.
void ssPathEncode(const char* in, char* out, size_t n);

// GET returning parsed JSON, straight off the socket. 200, the server's
// code, -1 for no connection, -2 for an answer that would not parse. A
// spool SpoolSync does not have reads as 404, see the .cpp.
int ssGetJson(const char* url, const char* api_key, JsonDocument& doc, const SsRead& how);

// POST or PUT with a JSON body. Any 2xx whose answer is a spool comes back
// as 200; a 2xx with anything else as -2, since nothing proves the write.
int ssSendJson(const char* method, const char* url, const SsServer& at,
               const String& body, const SsWrite& how);

// "<base>/api/v1/spools/<uuid><suffix>" for one of the scale's ids. False,
// with a log line, for an id this session never handed out: no request is
// made for it.
bool ssSpoolUrl(const SsServer& at, int spool_id, const char* suffix, char* out, size_t n);

// One spool as SpoolSync sends it, cut down to what the mapping reads.
int ssGetSpoolRaw(const SsServer& at, int spool_id, JsonDocument& raw, uint32_t timeout_ms,
                  DeserializationError* out_err = nullptr);

// PUT /spools/<uuid> with `body`, the answer dropped.
int ssPutSpool(const SsServer& at, int spool_id, const JsonDocument& body, uint32_t timeout_ms);
