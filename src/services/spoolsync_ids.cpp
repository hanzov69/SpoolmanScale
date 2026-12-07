#include "spoolsync_ids.h"

#include <stdlib.h>
#include <string.h>
#include <mutex>

#ifdef ARDUINO
#include <esp_heap_caps.h>
#endif

namespace {

struct Table {
  uint8_t* bytes;     // 16 per entry, entry i is id first + i
  int      count;
  int      max;
  // The id of entry 0. Moves past every number handed out when the table
  // is emptied, so a number from before - still held by a screen - names
  // nothing afterwards instead of the next server's spool.
  int      first;
};

Table s_tables[SS_ID_KINDS] = {
  { nullptr, 0, SS_IDS_SPOOLS_MAX, 1 },
  { nullptr, 0, SS_IDS_TYPES_MAX, 1 },
};
char s_bound[96] = "";
// The loop and the backend worker both read lists.
std::mutex s_lock;

void* tableAlloc(size_t n) {
#ifdef ARDUINO
  void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
  if (p) return p;
#endif
  return malloc(n);
}

int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// The 16 bytes of a UUID in its 8-4-4-4-12 spelling, either case. Anything
// else is no UUID: SpoolSync writes no other form.
bool parseUuid(const char* s, uint8_t out[16]) {
  if (!s || strlen(s) != 36) return false;
  int n = 0;
  for (int i = 0; i < 36; i++) {
    const bool dash = (i == 8 || i == 13 || i == 18 || i == 23);
    if (dash) {
      if (s[i] != '-') return false;
      continue;
    }
    const int hi = hexVal(s[i]);
    const int lo = hexVal(s[i + 1]);
    if (hi < 0 || lo < 0) return false;
    out[n++] = (uint8_t)((hi << 4) | lo);
    i++;
  }
  return n == 16;
}

void forgetLocked() {
  for (uint8_t k = 0; k < SS_ID_KINDS; k++) {
    s_tables[k].first += s_tables[k].count;
    s_tables[k].count = 0;
  }
}

}  // namespace

void ssIdsBind(const char* base_url) {
  if (!base_url) base_url = "";
  std::lock_guard<std::mutex> g(s_lock);
  if (strncmp(s_bound, base_url, sizeof(s_bound) - 1) == 0) return;
  forgetLocked();
  strncpy(s_bound, base_url, sizeof(s_bound) - 1);
  s_bound[sizeof(s_bound) - 1] = '\0';
}

int ssIdFor(SsIdKind kind, const char* uuid) {
  if (kind >= SS_ID_KINDS) return 0;
  uint8_t b[16];
  if (!parseUuid(uuid, b)) return 0;

  std::lock_guard<std::mutex> g(s_lock);
  Table& t = s_tables[kind];
  for (int i = 0; i < t.count; i++) {
    if (memcmp(t.bytes + (size_t)i * 16, b, 16) == 0) return t.first + i;
  }
  if (!t.bytes) {
    t.bytes = (uint8_t*)tableAlloc((size_t)t.max * 16);
    if (!t.bytes) return 0;
  }
  if (t.count >= t.max) return 0;
  memcpy(t.bytes + (size_t)t.count * 16, b, 16);
  return t.first + t.count++;
}

bool ssUuidFor(SsIdKind kind, int id, char* out, size_t out_size) {
  if (out && out_size) out[0] = '\0';
  if (kind >= SS_ID_KINDS || !out || out_size < SPOOLSYNC_UUID_LEN) return false;

  uint8_t b[16];
  {
    std::lock_guard<std::mutex> g(s_lock);
    const Table& t = s_tables[kind];
    if (id < t.first || id >= t.first + t.count || !t.bytes) return false;
    memcpy(b, t.bytes + (size_t)(id - t.first) * 16, 16);
  }

  static const char kHex[] = "0123456789abcdef";
  size_t o = 0;
  for (int i = 0; i < 16; i++) {
    if (i == 4 || i == 6 || i == 8 || i == 10) out[o++] = '-';
    out[o++] = kHex[b[i] >> 4];
    out[o++] = kHex[b[i] & 0x0f];
  }
  out[o] = '\0';
  return true;
}

int ssIdCount(SsIdKind kind) {
  if (kind >= SS_ID_KINDS) return 0;
  std::lock_guard<std::mutex> g(s_lock);
  return s_tables[kind].count;
}

void ssIdsForget() {
  std::lock_guard<std::mutex> g(s_lock);
  forgetLocked();
  s_bound[0] = '\0';
}
