// ESP32 Time Server
// Copyright Rob Latour, 2026
// License: MIT
// Website: https://github.com/roblatour/ESP32TimeServer
//

#pragma once

#include <stddef.h>
#include <stdint.h>

// ---- Sky view of the web page: the satellites in view (GSV) and used in the fix (GSA) ----
// The time has priority, so the GNSS reader task does next to nothing here: while the page asks for the sky view (the
// last call of gnss_sky_open() at most GNSS_SKY_OPEN_MS ago) it copies each GSV and GSA sentence with a correct checksum
// into a ring; otherwise it only notes when a GSV arrived. It never waits: the ring has no lock (one writer, each slot
// with a sequence number that the web server task checks before and after its copy). Everything else - putting the
// groups together, merging the signals of a satellite, the JSON text - runs in the web server task from a copy of the
// ring. The ring (about 13 kB) is allocated by the web server task at the first opening, like that of the console.

static constexpr uint32_t GNSS_SKY_OPEN_MS = 15000;   // recording goes on this long after a request (the page asks every 10 s)
static constexpr uint32_t GNSS_SKY_EXPIRY_MS = 10000; // an older group does not count (as GSV_GROUP_EXPIRY_US)
static constexpr uint32_t GNSS_SKY_FIRST_MS = 2500;   // recorded at least this long before the first answer (whole seconds)
static constexpr uint32_t GNSS_SKY_START_MS = 15000;  // "no GSV" and "no complete group" are not said before this time
static constexpr uint32_t GNSS_SKY_GSA_SET_MS = 900;  // the GSA sentences this long before the latest one belong to it
static constexpr size_t GNSS_SKY_TEXT_SIZE = 92;      // a sentence with its NUL (NMEA allows 82 characters); longer: dropped
// At least two seconds of a receiver that lists 64 satellites and signals (one GSV sentence per four) plus GSA
static constexpr size_t GNSS_SKY_SENTENCES = 128;
static constexpr size_t GNSS_SKY_GROUPS = 24;         // talker and signal, e.g. GPS L1 C/A
static constexpr size_t GNSS_SKY_MESSAGES = 16;       // sentences of one group (64 satellites)
static constexpr size_t GNSS_SKY_SATELLITES = 96;
static constexpr size_t GNSS_SKY_SIGNALS = 6;         // per satellite
static constexpr size_t GNSS_SKY_JSON_SIZE = 18 * 1024; // the longest answer fits (host test)

// ---- Reader task of custom/gnss_uart ----

// A GSV (gsv = true) or GSA sentence with a correct checksum
void gnss_sky_note(const char *sentence, bool gsv, uint32_t now_ms);

// ---- Web server task ----

struct gnss_sky_sentence_t
{
    uint32_t rx_ms; // esp_timer time in ms (wraps)
    char text[GNSS_SKY_TEXT_SIZE];
};

struct gnss_sky_signal_t
{
    uint8_t id;  // NMEA signal ID of the system (0 = not given)
    uint8_t cn0; // dB-Hz, 1 to 99
};

static constexpr int8_t GNSS_SKY_NO_ELEVATION = INT8_MIN;
static constexpr int16_t GNSS_SKY_NO_AZIMUTH = -1;

enum class gnss_sky_used_t : uint8_t
{
    unknown, // the receiver does not say it for this satellite
    no,
    yes
};

struct gnss_sky_satellite_t
{
    char system;       // RINEX letter: G GPS, R GLONASS, E Galileo, C BeiDou, J QZSS, I NavIC, S SBAS
    uint8_t number;    // within the system (GLONASS: slot, SBAS: PRN 120 to 158)
    int8_t elevation;  // degrees, GNSS_SKY_NO_ELEVATION = not known
    int16_t azimuth;   // 0 to 359 degrees, GNSS_SKY_NO_AZIMUTH = not known
    gnss_sky_used_t used;
    uint8_t signal_count;
    gnss_sky_signal_t signals[GNSS_SKY_SIGNALS]; // only signals with a C/N0
};

struct gnss_sky_group_t
{
    char talker[3];
    uint8_t signal;  // NMEA signal ID (0 = not given)
    uint8_t in_view; // as the receiver says
};

enum class gnss_sky_state_t : uint8_t
{
    ok,        // at least one complete group within the last GNSS_SKY_EXPIRY_MS
    waiting,   // the recording has just begun
    no_gsv,    // no GSV sentence within GNSS_SKY_EXPIRY_MS
    incomplete // GSV sentences arrive, but no complete group
};

struct gnss_sky_t
{
    gnss_sky_state_t state;
    uint32_t age_ms;    // of the newest complete group
    bool used_reported; // GSA sentences arrive
    bool truncated;     // more groups, satellites or signals than there is room for
    size_t group_count;
    gnss_sky_group_t groups[GNSS_SKY_GROUPS];
    size_t satellite_count;
    gnss_sky_satellite_t satellites[GNSS_SKY_SATELLITES]; // by system, then number
};

// Starts the recording or keeps it running for GNSS_SKY_OPEN_MS more. false: no memory for the ring.
bool gnss_sky_open(uint32_t now_ms);
// Copies the recorded sentences since the last start, oldest first; returns their number (at most GNSS_SKY_SENTENCES)
size_t gnss_sky_copy(gnss_sky_sentence_t *sentences, size_t capacity);
// Puts the sky view together from the sentences (oldest first); state only ok or incomplete. false: out of memory.
bool gnss_sky_build(const gnss_sky_sentence_t *sentences, size_t count, uint32_t now_ms, gnss_sky_t *sky);
// The state of an answer without a complete group (waiting, no_gsv, incomplete), and waiting for the first whole second
void gnss_sky_judge(uint32_t now_ms, gnss_sky_t *sky);
// The answer of GET /api/sky; false if it does not fit
bool gnss_sky_json(const gnss_sky_t &sky, char *text, size_t text_size);

// Constellation and number of an NMEA satellite number. system: RINEX letter of the talker or the GSA system ID, 0 for
// GN or an unknown one (then only by the number ranges). false: no satellite of these ranges.
bool gnss_sky_identify(char system, unsigned int nmea_number, char *found_system, uint8_t *number);
// Name of an NMEA signal ID (NMEA 0183 version 4.11), "" for 0, "?" for an unknown one
const char *gnss_sky_signal_name(char system, uint8_t id);
