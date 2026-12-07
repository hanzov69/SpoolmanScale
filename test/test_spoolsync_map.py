"""Compile the SpoolSync id table and mapping and check them against answers recorded
from a SpoolSync server (aab0267): ids, net weights out of gross ones, tag spellings."""
import subprocess
import sys
import tempfile
from pathlib import Path

root = Path(__file__).parents[1]

# The id table needs nothing but the standard library. The mapping reads JSON,
# so it needs ArduinoJson, which PlatformIO fetches with the first build.
json_dirs = sorted(root.glob(".pio/libdeps/*/ArduinoJson/src"))

ids_source = r'''
#include "services/spoolsync_ids.h"
#include <cassert>
#include <cstdio>
#include <cstring>

int main() {
  const char* a = "af9c09c5-4fa5-4d58-a413-bb9891432df8";
  const char* b = "dfb04ee9-3858-4583-97ae-f0d014521c85";
  ssIdsBind("https://spoolsync.lan");

  // A number the first time a uuid is seen, the same one ever after.
  assert(ssIdFor(SS_ID_SPOOL, a) == 1);
  assert(ssIdFor(SS_ID_SPOOL, b) == 2);
  assert(ssIdFor(SS_ID_SPOOL, a) == 1);
  assert(ssIdFor(SS_ID_SPOOL, "AF9C09C5-4FA5-4D58-A413-BB9891432DF8") == 1);
  // Spools and filament types count apart.
  assert(ssIdFor(SS_ID_TYPE, b) == 1);
  assert(ssIdCount(SS_ID_SPOOL) == 2 && ssIdCount(SS_ID_TYPE) == 1);

  // Nothing that is not a uuid gets a number.
  assert(ssIdFor(SS_ID_SPOOL, "") == 0);
  assert(ssIdFor(SS_ID_SPOOL, "12") == 0);
  assert(ssIdFor(SS_ID_SPOOL, "af9c09c5-4fa5-4d58-a413-bb9891432dfg") == 0);
  assert(ssIdFor(SS_ID_SPOOL, "af9c09c54fa54d58a413bb9891432df8") == 0);
  assert(ssIdFor(SS_ID_SPOOL, nullptr) == 0);

  // And back, in lower case.
  char out[SPOOLSYNC_UUID_LEN];
  assert(ssUuidFor(SS_ID_SPOOL, 2, out, sizeof(out)) && strcmp(out, b) == 0);
  assert(ssUuidFor(SS_ID_TYPE, 1, out, sizeof(out)) && strcmp(out, b) == 0);
  // A number nobody handed out fails, it never guesses.
  assert(!ssUuidFor(SS_ID_SPOOL, 3, out, sizeof(out)) && out[0] == '\0');
  assert(!ssUuidFor(SS_ID_SPOOL, 0, out, sizeof(out)));
  assert(!ssUuidFor(SS_ID_SPOOL, -1, out, sizeof(out)));
  char tiny[8];
  assert(!ssUuidFor(SS_ID_SPOOL, 1, tiny, sizeof(tiny)));

  // The same server again keeps the table, another one starts it over: the
  // old numbers must not reach the new server's spools.
  ssIdsBind("https://spoolsync.lan");
  assert(ssIdFor(SS_ID_SPOOL, b) == 2);
  ssIdsBind("https://other.lan");
  assert(ssIdCount(SS_ID_SPOOL) == 0);
  assert(!ssUuidFor(SS_ID_SPOOL, 1, out, sizeof(out)));
  assert(!ssUuidFor(SS_ID_SPOOL, 2, out, sizeof(out)));
  // ... and never by taking a number that was out before: a screen still
  // holding 1 or 2 must not reach this server's spools with it.
  assert(ssIdFor(SS_ID_SPOOL, b) == 3);
  assert(ssUuidFor(SS_ID_SPOOL, 3, out, sizeof(out)) && strcmp(out, b) == 0);

  // A full table says so with 0 rather than reusing a number.
  ssIdsForget();
  char u[SPOOLSYNC_UUID_LEN];
  const int first = ssIdFor(SS_ID_TYPE, "00000000-0000-4000-8000-000000000000");
  assert(first > 1);
  for (int i = 1; i < SS_IDS_TYPES_MAX; i++) {
    snprintf(u, sizeof(u), "00000000-0000-4000-8000-%012d", i);
    assert(ssIdFor(SS_ID_TYPE, u) == first + i);
  }
  assert(ssIdFor(SS_ID_TYPE, "ffffffff-0000-4000-8000-000000000000") == 0);
  assert(ssIdFor(SS_ID_TYPE, "00000000-0000-4000-8000-000000000007") == first + 7);
  return 0;
}
'''

map_source = r'''
#include "services/spoolsync_ids.h"
#include "services/spoolsync_map.h"
#include <cassert>
#include <cmath>
#include <cstring>

static bool near(float a, float b) { return std::fabs(a - b) < 0.01f; }

// As GET /spools/{id} answered on 07.12.2026, cut to one line per level.
static const char* kTypeTare = R"({
  "spoolId":"af9c09c5-4fa5-4d58-a413-bb9891432df8",
  "filamentTypeId":"edb0f47f-f86b-4514-88d5-c32ce6411279",
  "initialWeight_g":1250,"currentWeight_g":700,"coreWeight_g":null,
  "nfcTagId":"04:a1:b2:c3:d4:e5:f6","status":"ACTIVE",
  "notes":"on the top shelf [last_dried:2026-12-01] [drying:55 °C, 8 h]",
  "archivedAt":null,"createdAt":"2026-12-07T08:29:04.700Z",
  "filamentType":{"filamentTypeId":"edb0f47f-f86b-4514-88d5-c32ce6411279",
    "name":"PLA Test","brand":"SMS-TEST","color":"Test Red","colorHex":"#C12E1F",
    "material":"PLA","diameter_mm":1.75,"density_g_cm3":1.24,"spoolWeight_g":250,
    "netWeight_g":null,"nozzleTempMin":190,"nozzleTempMax":220,"bedTempMin":null,"bedTempMax":60},
  "spoolHolder":null,
  "storageLocations":[{"storageLocationId":"2185857f-a75a-4c55-b203-f63d08a186a0",
    "storageLocation":{"storageLocationId":"2185857f-a75a-4c55-b203-f63d08a186a0","name":"SMS-TEST Shelf"}}]
})";

static const char* kOwnCore = R"({
  "spoolId":"dfb04ee9-3858-4583-97ae-f0d014521c85",
  "filamentTypeId":"edb0f47f-f86b-4514-88d5-c32ce6411279",
  "initialWeight_g":1230,"currentWeight_g":200,"coreWeight_g":230,
  "nfcTagId":null,"status":"SPENT","notes":"",
  "archivedAt":"2026-12-07T08:30:00.000Z","createdAt":"2026-12-07T08:29:05.000Z",
  "filamentType":{"name":"Galaxy Black","brand":"SMS-TEST","color":"Black","colorHex":null,
    "material":"PETG","diameter_mm":1.75,"density_g_cm3":null,"spoolWeight_g":250,"netWeight_g":1000},
  "storageLocations":[]
})";

int main() {
  ssIdsBind("https://spoolsync.lan");

  // ---- weights are gross on the server and net on the scale ----
  JsonDocument raw, out;
  assert(!deserializeJson(raw, kTypeTare));
  assert(near(ssSpoolTare(raw.as<JsonObjectConst>()), 250));
  assert(ssMapSpool(raw.as<JsonObjectConst>(), out.to<JsonObject>()));
  assert(out["id"] == 1);
  assert(near(out["remaining_weight"], 450));     // 700 - 250
  assert(near(out["initial_weight"], 1000));      // 1250 - 250
  assert(near(out["used_weight"], 550));
  // The empty spool is the type's: not on the spool, so the tare popup names
  // the level it would be written to.
  assert(out["spool_weight"].isNull());
  assert(near(out["filament"]["spool_weight"], 250));
  assert(out["archived"] == false);
  assert(strcmp(out["registered"], "2026-12-07T08:29:04.700Z") == 0);
  assert(strcmp(out["location"], "SMS-TEST Shelf") == 0);
  assert(strcmp(out["extra"]["tag"], "04:a1:b2:c3:d4:e5:f6") == 0);
  assert(strcmp(out["extra"]["last_dried"], "2026-12-01") == 0);
  assert(strcmp(out["extra"]["drying"], "55 °C, 8 h") == 0);
  assert(out["filament"]["id"] == 1);
  assert(strcmp(out["filament"]["name"], "PLA Test Test Red") == 0);
  assert(strcmp(out["filament"]["material"], "PLA") == 0);
  assert(strcmp(out["filament"]["color_hex"], "C12E1F") == 0);
  assert(near(out["filament"]["weight"], 1000));  // no netWeight_g: the spool's own
  assert(out["filament"]["settings_extruder_temp"] == 220);
  assert(out["filament"]["x_extruder_temp_min"] == 190);
  assert(out["filament"]["settings_bed_temp"] == 60);
  assert(strcmp(out["filament"]["vendor"]["name"], "SMS-TEST") == 0);
  assert(out["filament"]["vendor"]["id"] == 0);

  // ---- a spool with its own empty weight, archived, weighed below it ----
  raw.clear(); out.clear();
  assert(!deserializeJson(raw, kOwnCore));
  assert(near(ssSpoolTare(raw.as<JsonObjectConst>()), 230));
  assert(ssMapSpool(raw.as<JsonObjectConst>(), out.to<JsonObject>()));
  assert(out["id"] == 2);
  assert(near(out["remaining_weight"], 0));       // 200 - 230, not below 0
  assert(near(out["initial_weight"], 1000));
  assert(near(out["spool_weight"], 230));
  assert(out["archived"] == true);
  assert(out["extra"]["tag"].isNull());
  assert(out["location"].isNull());
  assert(out["filament"]["id"] == 1);             // the same type as before
  // The colour is not said twice, and a missing hex is empty, not garbage.
  assert(strcmp(out["filament"]["name"], "Galaxy Black") == 0);
  assert(strcmp(out["filament"]["color_hex"], "") == 0);
  assert(near(out["filament"]["weight"], 1000));

  // ---- neither weight named: SpoolSync's own 200 g, on the scale as well ----
  raw.clear(); out.clear();
  assert(!deserializeJson(raw, R"({"spoolId":"11111111-0000-4000-8000-000000000001",
    "initialWeight_g":1200,"currentWeight_g":700,"filamentType":{}})"));
  assert(near(ssSpoolTare(raw.as<JsonObjectConst>()), SPOOLSYNC_DEFAULT_TARE_G));
  assert(ssMapSpool(raw.as<JsonObjectConst>(), out.to<JsonObject>()));
  assert(near(out["remaining_weight"], 500) && near(out["filament"]["spool_weight"], 200));
  // ---- an explicit 0 on the spool beats the type's 250: nothing comes off ----
  raw.clear(); out.clear();
  assert(!deserializeJson(raw, R"({"spoolId":"11111111-0000-4000-8000-000000000002",
    "initialWeight_g":1000,"currentWeight_g":700,"coreWeight_g":0,"filamentType":{"spoolWeight_g":250}})"));
  assert(ssMapSpool(raw.as<JsonObjectConst>(), out.to<JsonObject>()));
  assert(near(out["remaining_weight"], 700));
  // The scale's chain reads 0 as unset and must find no other level to use.
  assert(near(out["spool_weight"] | -1.0f, 0) && out["filament"]["spool_weight"].isNull());
  // ---- a spool without a usable id is not mapped at all ----
  raw.clear(); out.clear();
  assert(!deserializeJson(raw, R"({"spoolId":"x","currentWeight_g":500,"filamentType":{}})"));
  assert(!ssMapSpool(raw.as<JsonObjectConst>(), out.to<JsonObject>()));

  // ---- the filter keeps everything the mapping reads ----
  JsonDocument filter, kept, again;
  ssSpoolFilter(filter.to<JsonObject>());
  assert(!deserializeJson(kept, kTypeTare, DeserializationOption::Filter(filter)));
  assert(kept["spoolHolder"].isUnbound());
  assert(kept["storageLocations"][0]["storageLocationId"].isUnbound());
  assert(ssMapSpool(kept.as<JsonObjectConst>(), again.to<JsonObject>()));
  assert(near(again["remaining_weight"], 450) && near(again["initial_weight"], 1000));
  assert(strcmp(again["location"], "SMS-TEST Shelf") == 0);
  assert(strcmp(again["filament"]["name"], "PLA Test Test Red") == 0);
  assert(again["filament"]["settings_bed_temp"] == 60);

  // ---- tags: every spelling SpoolSync may hold one under ----
  char f[SS_TAG_FORMS][SS_TAG_FORM_LEN];
  // An NTAG: the colon form SpoolSync's own clients write, then plain hex.
  assert(ssTagForms("04:A1:B2:C3:D4:E5:F6", nullptr, f) == 2);
  assert(strcmp(f[0], "04:a1:b2:c3:d4:e5:f6") == 0 && strcmp(f[1], "04a1b2c3d4e5f6") == 0);
  assert(ssTagForms("04A1B2C3D4E5F6", "04A1B2C3D4E5F6", f) == 2);
  // A Bambu tag: the tray uuid as plain hex, then the chip both ways.
  assert(ssTagForms("F6FF8C41070B44AD9AEACBD729C14D00", "6B:EF:96:FF", f) == 3);
  assert(strcmp(f[0], "f6ff8c41070b44ad9aeacbd729c14d00") == 0);
  assert(strcmp(f[1], "6b:ef:96:ff") == 0 && strcmp(f[2], "6bef96ff") == 0);
  assert(ssTagForms("", nullptr, f) == 0);
  assert(ssTagForms("no hex", nullptr, f) == 0);

  char stored[SS_TAG_FORM_LEN];
  ssTagForStore("04:A1:B2:C3:D4:E5:F6", stored, sizeof(stored));
  assert(strcmp(stored, "04:a1:b2:c3:d4:e5:f6") == 0);
  ssTagForStore("F6FF8C41070B44AD9AEACBD729C14D00", stored, sizeof(stored));
  assert(strcmp(stored, "f6ff8c41070b44ad9aeacbd729c14d00") == 0);

  // ---- colours ----
  char hex[7];
  ssHex6("#99fffa", hex);   assert(strcmp(hex, "99FFFA") == 0);
  ssHex6("1D1E1EFF", hex);  assert(strcmp(hex, "1D1E1E") == 0);
  ssHex6("#12", hex);       assert(hex[0] == '\0');
  ssHex6(nullptr, hex);     assert(hex[0] == '\0');

  // ---- drying advice in the notes ----
  char dry[32];
  assert(ssDryingFromNotes("[drying:65 °C, 4 h] rest", dry, sizeof(dry)) && strcmp(dry, "65 °C, 4 h") == 0);
  assert(!ssDryingFromNotes("no marker", dry, sizeof(dry)));
  assert(!ssDryingFromNotes("[drying:]", dry, sizeof(dry)));
  assert(!ssDryingFromNotes(nullptr, dry, sizeof(dry)));
  return 0;
}
'''


def build_and_run(tmp, name, source, extra_sources, includes):
    cpp = Path(tmp) / (name + ".cpp")
    binary = Path(tmp) / name
    cpp.write_text(source)
    cmd = ["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(root / "src")]
    for inc in includes:
        cmd += ["-isystem", str(inc)]
    cmd += [str(cpp)] + [str(root / "src" / "services" / s) for s in extra_sources] + ["-o", str(binary)]
    subprocess.run(cmd, check=True)
    subprocess.run([str(binary)], check=True)


with tempfile.TemporaryDirectory() as tmp:
    build_and_run(tmp, "ids", ids_source, ["spoolsync_ids.cpp"], [])
    print("spoolsync ids: ok")
    if not json_dirs:
        # Not a failure: the checks above ran, and this half runs wherever the
        # firmware has been built once.
        print("spoolsync map: skipped, ArduinoJson not fetched yet (.pio/libdeps)")
        sys.exit(0)
    build_and_run(tmp, "map", map_source,
                  ["spoolsync_map.cpp", "spoolsync_ids.cpp", "dried_marker.cpp"], [json_dirs[0]])
    print("spoolsync map: ok")
