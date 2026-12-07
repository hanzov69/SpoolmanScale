// SpoolSync: a new spool, as a copy of one or from a tag. The rest of the
// adapter is spoolsync_api.cpp; both are declared in spoolsync_api.h.
#include "spoolsync_api.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <math.h>
#include <string.h>

#include "app/app_state.h"
#include "hardware/sd_logger.h"
#include "services/spoolsync_http.h"
#include "services/spoolsync_map.h"

#define SS_CREATE_TIMEOUT_MS  8000

// A new spool's weights, filament alone, and the empty spool SpoolSync is
// expected to subtract from it.
struct NewWeights {
  float initial_net;
  float remaining_net;
  float assumed_tare;
};

// POST /spools; the new spool's number in *out_spool_id.
//
// The body's two weights are gross, built on the assumed empty spool. The
// answer says what SpoolSync really subtracts - a type found by its
// description brings its own empty spool, and somebody may have changed one
// in between - and when that is another number the weights are written once
// more, so the spool reads the two net weights whichever it was.
static int postSpool(const SsServer& at, JsonDocument& body, const NewWeights& w,
                     int* out_spool_id, uint32_t timeout_ms) {
  if (out_spool_id) *out_spool_id = 0;
  char url[200];
  snprintf(url, sizeof(url), "%s" SS_API "/spools", at.base);
  body["initialWeight_g"] = ssRoundGrams(w.initial_net + w.assumed_tare);
  body["currentWeight_g"] = ssRoundGrams(w.remaining_net + w.assumed_tare);
  String out;
  serializeJson(body, out);

  JsonDocument filter;
  filter["spoolId"] = true;
  filter["filamentTypeId"] = true;
  filter["coreWeight_g"] = true;
  filter["filamentType"]["spoolWeight_g"] = true;
  JsonDocument answer;
  int code = ssSendJson("POST", url, at, out, SsWrite{ timeout_ms, &answer, &filter });
  if (code != 200) return code;

  const int id = ssIdFor(SS_ID_SPOOL, answer["spoolId"] | "");
  ssIdFor(SS_ID_TYPE, answer["filamentTypeId"] | "");
  if (out_spool_id) *out_spool_id = id;
  // Created, but the answer named no spool the scale can address.
  if (id <= 0) return -2;

  const float tare = ssSpoolTare(answer.as<JsonObjectConst>());
  if (fabsf(tare - w.assumed_tare) >= 0.5f) {
    JsonDocument fix;
    fix["initialWeight_g"] = ssRoundGrams(w.initial_net + tare);
    fix["currentWeight_g"] = ssRoundGrams(w.remaining_net + tare);
    const int fc = ssPutSpool(at, id, fix, timeout_ms);
    logSDf("SpoolSync: new spool %d is weighed against %.0f g, not %.0f: weights rewritten, HTTP %d",
           id, tare, w.assumed_tare, fc);
  }
  return 200;
}

int spoolsyncCreateSpool(const SsServer& at, const SsSpoolCopy& copy, int* out_spool_id,
                         uint32_t timeout_ms) {
  if (out_spool_id) *out_spool_id = 0;
  if (!ssReady(at)) return -1;

  // The template, as SpoolSync has it: whether its empty spool is its own
  // or its type's decides where the copy's goes, and it names the type even
  // when the caller's filament id is not one of this session's.
  char type_uuid[SPOOLSYNC_UUID_LEN] = "";
  bool  own_core = false;
  float server_tare = SPOOLSYNC_DEFAULT_TARE_G;
  if (copy.template_spool_id > 0) {
    JsonDocument raw;
    int code = ssGetSpoolRaw(at, copy.template_spool_id, raw, timeout_ms);
    if (code != 200) {
      logSDf("SpoolSync: copy template %d unreadable (HTTP %d), nothing created",
             copy.template_spool_id, code);
      return code;
    }
    snprintf(type_uuid, sizeof(type_uuid), "%s", raw["filamentTypeId"] | "");
    own_core    = !raw["coreWeight_g"].isNull();
    server_tare = ssSpoolTare(raw.as<JsonObjectConst>());
  }
  if (!type_uuid[0] && !ssUuidFor(SS_ID_TYPE, copy.filament_id, type_uuid, sizeof(type_uuid))) {
    logSDf("SpoolSync: copy without a template spool or a known filament (%d)", copy.filament_id);
    return -1;
  }

  // What SpoolSync will subtract from the copy: its own empty spool where
  // it gets one, the type's otherwise.
  const bool  keep_core = own_core && copy.spool_weight > 0.0f;
  const float tare      = keep_core ? copy.spool_weight : server_tare;

  JsonDocument body;
  body["filamentTypeId"] = type_uuid;
  if (keep_core) body["coreWeight_g"] = ssRoundGrams(copy.spool_weight);
  return postSpool(at, body, NewWeights{ copy.initial_net, copy.remaining_net, tare },
                   out_spool_id, timeout_ms);
}

// ------------------------------------------------------------
//  FROM A TAG
// ------------------------------------------------------------

// The type a tag's filament is filed as: SpoolSync keeps the product and
// the colour apart, "PLA Tough+" in "Cyan".
static void tagTypeName(const TagCreateInput& in, char* out, size_t n) {
  if (in.db_name[0])       snprintf(out, n, "%s", in.db_name);
  else if (in.product[0])  snprintf(out, n, "%s", in.product);
  else if (in.subtype[0])  snprintf(out, n, "%s %s", in.material, in.subtype);
  else                     snprintf(out, n, "%s", in.material);
}

// English first: SpoolSync's catalogue is English, and the type is found
// again by this very string.
static const char* tagTypeColor(const TagCreateInput& in) {
  return in.color_name_en[0] ? in.color_name_en : in.color_name;
}

void spoolsyncPlanTagFilament(const SsServer& at, const TagCreateInput& in,
                              TagFilamentPlan* plan) {
  if (!ssReady(at)) { plan->state = TFS_FAILED; plan->http_code = -1; return; }

  char name[96];
  tagTypeName(in, name, sizeof(name));
  const char* color = tagTypeColor(in);
  snprintf(plan->name, sizeof(plan->name), "%s%s%s", name, color[0] ? " " : "", color);
  plan->spool_weight_g = in.spool_weight_g;
  plan->extruder_temp  = in.temp_max;

  // The types of this brand and material whose name matches, then the one
  // that is the same in all four fields SpoolSync itself finds a type by
  // (brand, name, material, colour) when a spool is created with a type's
  // description instead of its id.
  // Three bytes for one at worst: the name is at most 95 bytes.
  char brand_q[100], material_q[60], name_q[300];
  ssPathEncode(in.vendor, brand_q, sizeof(brand_q));
  ssPathEncode(in.material, material_q, sizeof(material_q));
  ssPathEncode(name, name_q, sizeof(name_q));
  String url = String(at.base) + SS_API "/filament-types/page?limit=200&brand=" + brand_q
             + "&material=" + material_q + "&search=" + name_q;

  JsonDocument filter;
  JsonObject one = filter["items"].to<JsonArray>().add<JsonObject>();
  static const char* const kKeys[] = { "filamentTypeId", "name", "brand", "material",
                                       "color", "spoolWeight_g" };
  for (const char* k : kKeys) one[k] = true;

  SsPsramAllocator alloc;
  JsonDocument doc(&alloc);
  const int code = ssGetJson(url.c_str(), at.key, doc,
                             SsRead{ SS_CREATE_TIMEOUT_MS, nullptr, &filter, nullptr });
  if (code == 403) {
    // A token without filament_types:view. The spool can still be created:
    // SpoolSync finds or makes the type itself. The code stays in the plan,
    // so the create knows nobody looked.
    plan->state = TFS_CREATE_TAG;
    plan->http_code = 403;
    return;
  }
  if (code != 200) { plan->state = TFS_FAILED; plan->http_code = code; return; }

  plan->state = TFS_CREATE_TAG;
  for (JsonObjectConst t : doc["items"].as<JsonArrayConst>()) {
    // Exact, as SpoolSync compares them; only the filter above ignores case.
    if (strcmp(t["brand"] | "", in.vendor) != 0)      continue;
    if (strcmp(t["name"] | "", name) != 0)            continue;
    if (strcmp(t["material"] | "", in.material) != 0) continue;
    if (strcmp(t["color"] | "", color) != 0)          continue;
    const int id = ssIdFor(SS_ID_TYPE, t["filamentTypeId"] | "");
    // No number for it: created by description, which finds it again.
    if (id <= 0) break;
    plan->state       = TFS_FOUND;
    plan->filament_id = id;
    plan->found_spool_weight_g = (int)lroundf(t["spoolWeight_g"] | 0.0f);
    break;
  }
}

// The description SpoolSync finds or makes a filament type by.
static void fillTypeData(JsonObject t, const TagCreateInput& in) {
  char name[96];
  tagTypeName(in, name, sizeof(name));
  const char* color = tagTypeColor(in);
  t["brand"]    = in.vendor;
  t["name"]     = name;
  t["material"] = in.material;
  if (color[0]) t["color"] = color;
  if (in.color_hex[0]) {
    char hex[8];
    snprintf(hex, sizeof(hex), "#%s", in.color_hex);
    t["colorHex"] = hex;
  }
  t["diameter_mm"] = in.diameter_mm > 0.0f ? in.diameter_mm : TAG_CREATE_DIAMETER_MM;
  if (in.db_density > 0.0f) t["density_g_cm3"] = in.db_density;
}

int spoolsyncCreateFromTag(const SsServer& at, const TagCreateInput& in,
                           const TagFilamentPlan& plan, const SsNewSpoolWeights& weights,
                           int* out_spool_id) {
  if (out_spool_id) *out_spool_id = 0;
  if (!ssReady(at)) return -1;

  // The empty spool the new spool is weighed against, and the level it
  // comes from (tagCreateTare()).
  uint8_t from = TARE_NONE;
  const int tare = tagCreateTare(in, plan, &from, nullptr);

  JsonDocument body;
  float server_tare;   // what SpoolSync will subtract from this spool

  char type_uuid[SPOOLSYNC_UUID_LEN];
  if (plan.state == TFS_FOUND && ssUuidFor(SS_ID_TYPE, plan.filament_id, type_uuid, sizeof(type_uuid))) {
    body["filamentTypeId"] = type_uuid;
    // The type's own empty spool stays the type's. Only a weight from
    // elsewhere - a catalog pick, the maker's fixed core where the type
    // names none - goes on the spool.
    if (from == TARE_FILAMENT || tare <= 0) {
      server_tare = plan.found_spool_weight_g > 0 ? (float)plan.found_spool_weight_g
                                                  : SPOOLSYNC_DEFAULT_TARE_G;
    } else {
      body["coreWeight_g"] = tare;
      server_tare = (float)tare;
    }
  } else {
    JsonObject t = body["filamentTypeData"].to<JsonObject>();
    fillTypeData(t, in);
    // A new type takes the empty spool with it, so the next spool of it
    // starts from the same number; without one SpoolSync assumes its 200 g.
    // Only when the plan looked and found no such type: SpoolSync writes this
    // weight onto a type it finds by the description, and a plan that could
    // not look (403) must not overwrite a weight somebody stored. The spool
    // then carries it as its own instead.
    const bool looked = plan.http_code != 403;
    if (tare > 0 && looked)  t["spoolWeight_g"] = tare;
    if (tare > 0 && !looked) body["coreWeight_g"] = tare;
    server_tare = tare > 0 ? (float)tare : SPOOLSYNC_DEFAULT_TARE_G;
  }

  // A pick for this spool alone outranks both, and stays off the type:
  // there it would become the weight of every spool of it.
  if (weights.chosen_tare_g > 0) {
    if (!body["filamentTypeData"].isNull()) body["filamentTypeData"].remove("spoolWeight_g");
    body["coreWeight_g"] = weights.chosen_tare_g;
    server_tare = (float)weights.chosen_tare_g;
  }

  return postSpool(at, body,
                   NewWeights{ (float)weights.label_net, weights.remaining_net, server_tare },
                   out_spool_id, SS_CREATE_TIMEOUT_MS);
}
