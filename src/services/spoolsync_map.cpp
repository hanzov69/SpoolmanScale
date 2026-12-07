#include "spoolsync_map.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "services/dried_marker.h"
#include "services/spoolsync_ids.h"

float ssSpoolTare(JsonObjectConst spool) {
  JsonVariantConst core = spool["coreWeight_g"];
  if (!core.isNull()) return core.as<float>();
  JsonVariantConst type = spool["filamentType"]["spoolWeight_g"];
  if (!type.isNull()) return type.as<float>();
  return SPOOLSYNC_DEFAULT_TARE_G;
}

void ssHex6(const char* in, char out[7]) {
  out[0] = '\0';
  if (!in) return;
  if (*in == '#') in++;
  for (int i = 0; i < 6; i++) {
    if (!isxdigit((unsigned char)in[i])) return;
  }
  for (int i = 0; i < 6; i++) out[i] = (char)toupper((unsigned char)in[i]);
  out[6] = '\0';
}

bool ssDryingFromNotes(const char* notes, char* out, size_t out_size) {
  if (!notes || !out || out_size < 2) return false;
  const char* p = strstr(notes, SS_DRYING_MARKER);
  if (!p) return false;
  p += strlen(SS_DRYING_MARKER);
  const char* end = strchr(p, ']');
  if (!end || end == p || (size_t)(end - p) >= out_size) return false;
  memcpy(out, p, end - p);
  out[end - p] = '\0';
  return true;
}

// Whether `text` already says `word`, ignoring case: a type named
// "Galaxy Black" in colour "Black" is not shown as "Galaxy Black Black".
static bool saysWord(const char* text, const char* word) {
  const size_t wl = strlen(word);
  if (wl == 0) return true;
  for (const char* p = text; *p; p++) {
    if (strncasecmp(p, word, wl) == 0) return true;
  }
  return false;
}

bool ssMapSpool(JsonObjectConst src, JsonObject dst) {
  const int id = ssIdFor(SS_ID_SPOOL, src["spoolId"] | "");
  if (id <= 0) return false;
  dst["id"] = id;

  const float tare = ssSpoolTare(src);
  float remaining = (src["currentWeight_g"] | 0.0f) - tare;
  if (remaining < 0.0f) remaining = 0.0f;
  float initial = (src["initialWeight_g"] | 0.0f) - tare;
  if (initial < 0.0f) initial = 0.0f;
  dst["remaining_weight"] = remaining;
  dst["initial_weight"]   = initial;
  dst["used_weight"]      = (initial > remaining) ? initial - remaining : 0.0f;

  // Only a weight the spool itself carries. One that comes from the type is
  // left to filament.spool_weight below, so the tare popup names the level
  // it would really be written to (spoolTare()).
  JsonVariantConst core = src["coreWeight_g"];
  if (!core.isNull()) dst["spool_weight"] = core.as<float>();

  dst["archived"] = !src["archivedAt"].isNull();

  const char* created = src["createdAt"] | (const char*)nullptr;
  if (created) dst["registered"] = created;

  // A spool may sit in several locations in SpoolSync's model; the scale
  // shows one and writes one, which replaces the others.
  const char* loc = src["storageLocations"][0]["storageLocation"]["name"] | (const char*)nullptr;
  if (loc && loc[0]) dst["location"] = loc;

  const char* notes = src["notes"] | (const char*)nullptr;
  if (notes && notes[0]) dst["comment"] = notes;

  JsonObject extra = dst["extra"].to<JsonObject>();
  const char* tag = src["nfcTagId"] | "";
  if (tag[0]) extra["tag"] = tag;
  char dried[DRIED_MARKER_DAY_MAX];
  if (driedMarkerParse(notes, dried, sizeof(dried))) extra["last_dried"] = dried;
  char drying[32];
  if (ssDryingFromNotes(notes, drying, sizeof(drying))) extra["drying"] = drying;

  JsonObjectConst type = src["filamentType"];
  JsonObject f = dst["filament"].to<JsonObject>();
  f["id"]       = ssIdFor(SS_ID_TYPE, src["filamentTypeId"] | "");
  f["material"] = type["material"] | "";

  const char* name  = type["name"]  | "";
  const char* color = type["color"] | "";
  char shown[96];
  if (name[0] && color[0] && !saysWord(name, color)) snprintf(shown, sizeof(shown), "%s %s", name, color);
  else snprintf(shown, sizeof(shown), "%s", name[0] ? name : color);
  f["name"] = shown;

  char hex[7];
  ssHex6(type["colorHex"] | "", hex);
  f["color_hex"] = hex;

  const float net = type["netWeight_g"] | 0.0f;
  f["weight"] = (net > 0.0f) ? net : initial;
  // The type's empty spool, or SpoolSync's 200 g where the type names none,
  // so the scale's chain (spoolTare()) ends on the number the server
  // subtracts. That chain reads 0 as "not set" and would walk on to this
  // level; a spool that carries an explicit 0 is therefore given none here.
  JsonVariantConst type_tare = type["spoolWeight_g"];
  const bool core_is_zero = !core.isNull() && core.as<float>() <= 0.0f;
  if (!core_is_zero)
    f["spool_weight"] = type_tare.isNull() ? SPOOLSYNC_DEFAULT_TARE_G : type_tare.as<float>();

  const float diameter = type["diameter_mm"] | 0.0f;
  if (diameter > 0.0f) f["diameter"] = diameter;
  const float density = type["density_g_cm3"] | 0.0f;
  if (density > 0.0f) f["density"] = density;

  // The nozzle range, for the label: Spoolman's one temperature takes the
  // upper end, the lower one a name of the scale's own (as for BamBuddy).
  const int t_min = type["nozzleTempMin"] | 0;
  const int t_max = type["nozzleTempMax"] | 0;
  if (t_max > 0) f["settings_extruder_temp"] = t_max;
  else if (t_min > 0) f["settings_extruder_temp"] = t_min;
  if (t_min > 0 && t_min < t_max) f["x_extruder_temp_min"] = t_min;
  const int bed = type["bedTempMax"] | (type["bedTempMin"] | 0);
  if (bed > 0) f["settings_bed_temp"] = bed;

  // No vendor object in SpoolSync: the brand is a string on the type. The
  // id stays 0, so the vendor tare scope has nothing to write to.
  JsonObject vendor = f["vendor"].to<JsonObject>();
  vendor["id"]   = 0;
  vendor["name"] = type["brand"] | "";
  return true;
}

void ssSpoolFilter(JsonObject one) {
  static const char* const kSpool[] = {
    "spoolId", "filamentTypeId", "initialWeight_g", "currentWeight_g",
    "coreWeight_g", "nfcTagId", "notes", "archivedAt", "createdAt",
  };
  for (const char* k : kSpool) one[k] = true;
  static const char* const kType[] = {
    "name", "brand", "color", "colorHex", "material", "diameter_mm",
    "density_g_cm3", "spoolWeight_g", "netWeight_g", "nozzleTempMin",
    "nozzleTempMax", "bedTempMin", "bedTempMax",
  };
  JsonObject type = one["filamentType"].to<JsonObject>();
  for (const char* k : kType) type[k] = true;
  one["storageLocations"][0]["storageLocation"]["name"] = true;
}

// ------------------------------------------------------------
//  TAGS
// ------------------------------------------------------------

// Hex digits only, lower case. Returns the number of digits.
static size_t lowerHex(const char* in, char* out, size_t n) {
  size_t j = 0;
  for (; in && *in && j + 1 < n; in++) {
    if (isxdigit((unsigned char)*in)) out[j++] = (char)tolower((unsigned char)*in);
  }
  out[j] = '\0';
  return j;
}

// ISO 14443 UIDs are 4, 7 or 10 bytes, ISO 15693 ones 8: the lengths
// SpoolSync itself takes for a chip UID (utils/openPrintTagUuid.js).
static bool isUidLength(size_t hex_digits) {
  return hex_digits == 8 || hex_digits == 14 || hex_digits == 16 || hex_digits == 20;
}

static void colonForm(const char* hex, char* out, size_t n) {
  size_t o = 0;
  for (size_t i = 0; hex[i] && hex[i + 1] && o + 3 < n; i += 2) {
    if (i) out[o++] = ':';
    out[o++] = hex[i];
    out[o++] = hex[i + 1];
  }
  out[o] = '\0';
}

static void addForm(char out[SS_TAG_FORMS][SS_TAG_FORM_LEN], uint8_t* count, const char* form) {
  if (!form[0] || *count >= SS_TAG_FORMS) return;
  for (uint8_t i = 0; i < *count; i++) {
    if (strcmp(out[i], form) == 0) return;
  }
  snprintf(out[*count], SS_TAG_FORM_LEN, "%s", form);
  (*count)++;
}

static void addIdentity(char out[SS_TAG_FORMS][SS_TAG_FORM_LEN], uint8_t* count, const char* id) {
  if (!id || !id[0]) return;
  char hex[SS_TAG_FORM_LEN];
  const size_t digits = lowerHex(id, hex, sizeof(hex));
  // The shortest thing a tag goes by is a 4 byte UID. Fewer digits are the
  // stray hex letters of some other text, and no spool is asked for by those.
  if (digits < 8) return;
  if (isUidLength(digits)) {
    char colon[SS_TAG_FORM_LEN];
    colonForm(hex, colon, sizeof(colon));
    addForm(out, count, colon);
  }
  addForm(out, count, hex);
}

uint8_t ssTagForms(const char* tag, const char* chip,
                   char out[SS_TAG_FORMS][SS_TAG_FORM_LEN]) {
  uint8_t count = 0;
  addIdentity(out, &count, tag);
  if (chip && chip != tag) addIdentity(out, &count, chip);
  return count;
}

void ssTagForStore(const char* tag, char* out, size_t out_size) {
  if (!out || out_size == 0) return;
  out[0] = '\0';
  char forms[SS_TAG_FORMS][SS_TAG_FORM_LEN];
  if (ssTagForms(tag, nullptr, forms) > 0) snprintf(out, out_size, "%s", forms[0]);
}
