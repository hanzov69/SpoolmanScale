#include "spoolsync_http.h"
#include "services/backend_http.h"

#include <HTTPClient.h>
#include <ctype.h>
#include <math.h>
#include <string.h>

#include "hardware/sd_logger.h"
#include "services/http_progress.h"
#include "services/spoolsync_map.h"

// An error answer in the log: enough for the message, not the stack trace a
// development server appends.
#define SS_ERR_LOG_LEN 120

void* SsPsramAllocator::allocate(size_t size) {
  void* ptr = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
  if (!ptr) ptr = malloc(size);
  return ptr;
}
void SsPsramAllocator::deallocate(void* pointer) { heap_caps_free(pointer); }
void* SsPsramAllocator::reallocate(void* ptr, size_t new_size) {
  void* p = heap_caps_realloc(ptr, new_size, MALLOC_CAP_SPIRAM);
  if (!p) p = realloc(ptr, new_size);
  return p;
}

bool ssReady(const SsServer& at) {
  if (!at.base || strlen(at.base) <= 7) return false;   // longer than "http://"
  ssIdsBind(at.base);
  return true;
}

float ssRoundGrams(float g) {
  return (float)lroundf(g);
}

void ssPathEncode(const char* in, char* out, size_t n) {
  static const char kHex[] = "0123456789ABCDEF";
  size_t o = 0;
  for (; in && *in && o + 4 < n; in++) {
    const unsigned char c = (unsigned char)*in;
    if (isalnum(c) || c == '-' || c == '_' || c == '.') {
      out[o++] = (char)c;
    } else {
      out[o++] = '%';
      out[o++] = kHex[c >> 4];
      out[o++] = kHex[c & 0x0f];
    }
  }
  out[o] = '\0';
}

static void addToken(HTTPClient& http, const char* api_key) {
  if (!api_key || !api_key[0]) return;
  char value[96];
  snprintf(value, sizeof(value), "Bearer %s", api_key);
  http.addHeader("Authorization", value);
}

// SpoolSync answers a spool it does not have with 500 "No Spool found" on
// the routes that read first (Prisma's findUniqueOrThrow is not among the
// errors its handler maps), and with 404 "Record not found." on the ones
// that write first. Both mean the same to a caller, and 404 is the one the
// firmware knows.
static int notFoundAs404(int code, const String& body) {
  if (code == 500 && body.indexOf("No ") >= 0 && body.indexOf(" found") >= 0) return 404;
  return code;
}

int ssGetJson(const char* url, const char* api_key, JsonDocument& doc, const SsRead& how) {
  BackendHttp http;
  if (!http.begin(url)) return -1;
  http.setTimeout(how.timeout_ms);
  addToken(http, api_key);

  int code = http.GET();
  if (code != 200) {
    if (code > 0) {
      String err = http.getString();
      code = notFoundAs404(code, err);
      // 404 is an answer ("no spool holds this tag"), not worth a line.
      if (code != 404) {
        if (err.length() > SS_ERR_LOG_LEN) err = err.substring(0, SS_ERR_LOG_LEN);
        logSDf("SpoolSync: GET %s -> %d %s", url, code, err.c_str());
      }
    }
    http.end();
    return code;
  }

  // Deserialised straight off the socket, never via getString(): a list
  // page is larger than the free heap. Wrapped only while somebody is
  // listening for progress.
  DeserializationError err = DeserializationError::Ok;
  if (httpProgressActive()) {
    HttpProgressStream ps(http.getStream(), how.progress ? *how.progress : 0);
    err = how.filter ? deserializeJson(doc, ps, DeserializationOption::Filter(*how.filter))
                     : deserializeJson(doc, ps);
    if (how.progress) *how.progress = ps.total();
  } else {
    err = how.filter
      ? deserializeJson(doc, http.getStream(), DeserializationOption::Filter(*how.filter))
      : deserializeJson(doc, http.getStream());
  }
  http.end();

  if (how.out_err) *how.out_err = err;
  if (err) {
    logSDf("SpoolSync: JSON parse failed (%s) on %s", err.c_str(), url);
    return -2;
  }
  return 200;
}

int ssSendJson(const char* method, const char* url, const SsServer& at,
               const String& body, const SsWrite& how) {
  BackendHttp http;
  if (!http.begin(url)) return -1;
  http.setTimeout(how.timeout_ms);
  http.addHeader("Content-Type", "application/json");
  addToken(http, at.key);

  int code = http.sendRequest(method, (uint8_t*)body.c_str(), body.length());
  if (code >= 200 && code < 300) {
    // Every write answers with the spool it wrote. That is asked for even
    // when the caller keeps nothing: a 200 from the web interface's own page
    // or a proxy's login form is no saved weight.
    JsonDocument own_filter, own_answer;
    JsonDocument& filter = how.filter ? *how.filter : own_filter;
    JsonDocument& answer = how.out ? *how.out : own_answer;
    filter["spoolId"] = true;
    const DeserializationError err =
      deserializeJson(answer, http.getStream(), DeserializationOption::Filter(filter));
    http.end();
    if (err || !answer["spoolId"].is<const char*>()) {
      logSDf("SpoolSync: %s %s answered %d without a spool (%s)", method, url, code, err.c_str());
      answer.clear();
      return -2;
    }
    return 200;
  }

  if (code > 0) {
    String err = http.getString();
    code = notFoundAs404(code, err);
    if (err.length() > SS_ERR_LOG_LEN) err = err.substring(0, SS_ERR_LOG_LEN);
    logSDf("SpoolSync: %s %s -> %d %s", method, url, code, err.c_str());
  } else {
    logSDf("SpoolSync: %s %s -> transport error %d", method, url, code);
  }
  http.end();
  return code;
}

bool ssSpoolUrl(const SsServer& at, int spool_id, const char* suffix, char* out, size_t n) {
  char uuid[SPOOLSYNC_UUID_LEN];
  if (!ssUuidFor(SS_ID_SPOOL, spool_id, uuid, sizeof(uuid))) {
    logSDf("SpoolSync: spool id %d is not one of this session's, nothing sent", spool_id);
    return false;
  }
  snprintf(out, n, "%s" SS_API "/spools/%s%s", at.base, uuid, suffix ? suffix : "");
  return true;
}

int ssGetSpoolRaw(const SsServer& at, int spool_id, JsonDocument& raw, uint32_t timeout_ms,
                  DeserializationError* out_err) {
  char url[200];
  if (!ssSpoolUrl(at, spool_id, "", url, sizeof(url))) return -1;
  JsonDocument filter;
  ssSpoolFilter(filter.to<JsonObject>());
  return ssGetJson(url, at.key, raw, SsRead{ timeout_ms, out_err, &filter, nullptr });
}

int ssPutSpool(const SsServer& at, int spool_id, const JsonDocument& body, uint32_t timeout_ms) {
  char url[200];
  if (!ssSpoolUrl(at, spool_id, "", url, sizeof(url))) return -1;
  String out;
  serializeJson(body, out);
  return ssSendJson("PUT", url, at, out, SsWrite{ timeout_ms, nullptr, nullptr });
}
