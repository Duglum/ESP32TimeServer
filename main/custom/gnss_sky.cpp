// ESP32 Time Server
// Copyright Rob Latour, 2026
// License: MIT
// Website: https://github.com/roblatour/ESP32TimeServer
//

#include "gnss_sky.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>

#include "core/json_writer.h"

namespace
{
    // ---- Ring of sentences: written by the reader task only, never waits ----
    static_assert(GNSS_SKY_TEXT_SIZE % 4 == 0, "copied in words");
    static constexpr size_t TEXT_WORDS = GNSS_SKY_TEXT_SIZE / 4;
    // 32-bit atomics only: 64-bit ones need a lock on this CPU
    static_assert(std::atomic<uint32_t>::is_always_lock_free, "no lock in the reader task");

    struct slot_t
    {
        std::atomic<uint32_t> seq; // number of the sentence it holds + 1, 0 while it is written
        std::atomic<uint32_t> rx_ms;
        std::atomic<uint32_t> words[TEXT_WORDS];
    };

    std::atomic<slot_t *> s_ring{nullptr};
    std::atomic<uint32_t> s_head{0};       // sentences recorded so far
    std::atomic<uint32_t> s_open_until_ms{0}; // recording until then; 0 = off
    std::atomic<uint32_t> s_last_gsv_ms{0};
    std::atomic<bool> s_gsv_seen{false};
    // Only used by the web server task
    uint32_t s_start_head = 0;
    uint32_t s_start_ms = 0;

    struct sentence_t
    {
        uint32_t rx_ms; // esp_timer time in ms (wraps)
        char text[GNSS_SKY_TEXT_SIZE];
    };

    // Web server task: one sentence of the ring. false: overwritten since, or while it was copied
    bool read_sentence(const slot_t *ring, uint32_t number, sentence_t &sentence)
    {
        const slot_t &slot = ring[number % GNSS_SKY_SENTENCES];
        if (slot.seq.load(std::memory_order_acquire) != number + 1)
            return false;
        sentence.rx_ms = slot.rx_ms.load(std::memory_order_relaxed);
        for (size_t w = 0; w < TEXT_WORDS; ++w)
        {
            const uint32_t word = slot.words[w].load(std::memory_order_relaxed);
            memcpy(sentence.text + w * 4, &word, 4);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        sentence.text[GNSS_SKY_TEXT_SIZE - 1] = '\0';
        return slot.seq.load(std::memory_order_relaxed) == number + 1;
    }

    bool at_or_after(uint32_t a_ms, uint32_t b_ms)
    {
        return static_cast<int32_t>(a_ms - b_ms) >= 0;
    }

    // Age of a time stamp; one that the reader task took just after now_ms is 0 ms old, not 49 days
    uint32_t age_of(uint32_t now_ms, uint32_t then_ms)
    {
        const uint32_t age_ms = now_ms - then_ms;
        return age_ms > UINT32_MAX - 1000 ? 0 : age_ms;
    }

    // ---- Fields of a sentence ----
    static constexpr size_t MAX_FIELDS = 24; // GSV: type, 3 numbers, 4 satellites of 4 fields, signal ID

    struct fields_t
    {
        char text[GNSS_SKY_TEXT_SIZE];
        const char *field[MAX_FIELDS]; // without the "$" and the checksum
        size_t count;
    };

    // false: more fields than a GSV or GSA sentence has
    bool split(const char *sentence, fields_t &f)
    {
        f.count = 0;
        size_t length = strnlen(sentence, sizeof(f.text) - 1);
        memcpy(f.text, sentence, length);
        f.text[length] = '\0';
        if (f.text[0] != '$')
            return false;
        char *star = strchr(f.text, '*');
        if (star != nullptr)
            *star = '\0';
        char *cursor = f.text + 1;
        for (;;)
        {
            if (f.count == MAX_FIELDS)
                return false;
            f.field[f.count++] = cursor;
            char *comma = strchr(cursor, ',');
            if (comma == nullptr)
                return true;
            *comma = '\0';
            cursor = comma + 1;
        }
    }

    // Whole number of at most 3 digits, a sign and decimals (cut) allowed. false: empty or something else
    bool parse_number(const char *text, int *value)
    {
        const bool negative = *text == '-';
        if (negative)
            ++text;
        int number = 0;
        int digits = 0;
        for (; *text >= '0' && *text <= '9'; ++text)
        {
            if (++digits > 3)
                return false;
            number = number * 10 + (*text - '0');
        }
        if (digits == 0)
            return false;
        if (*text == '.')
            for (++text; *text >= '0' && *text <= '9'; ++text)
            {
            }
        if (*text != '\0')
            return false;
        *value = negative ? -number : number;
        return true;
    }

    // Signal ID: one or two hexadecimal digits, empty = 0
    bool parse_signal(const char *text, uint8_t *id)
    {
        unsigned int value = 0;
        size_t digits = 0;
        for (; *text != '\0'; ++text)
        {
            const char c = *text;
            const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (digit < 0 || ++digits > 2)
                return false;
            value = value * 16 + static_cast<unsigned int>(digit);
        }
        *id = static_cast<uint8_t>(value);
        return true;
    }

    char talker_system(const char *talker)
    {
        static const struct
        {
            char talker[3];
            char system;
        } systems[] = {{"GP", 'G'}, {"GL", 'R'}, {"GA", 'E'}, {"GB", 'C'}, {"BD", 'C'}, {"GQ", 'J'}, {"QZ", 'J'}, {"PQ", 'J'}, {"GI", 'I'}, {"IR", 'I'}};
        for (const auto &entry : systems)
            if (strncmp(entry.talker, talker, 2) == 0)
                return entry.system;
        return 0; // GN
    }

    bool is_type(const fields_t &f, const char *type)
    {
        return strlen(f.field[0]) == 5 && strcmp(f.field[0] + 2, type) == 0;
    }

    // ---- GSV ----
    struct gsv_header_t
    {
        uint8_t message_count;
        uint8_t message_number;
        uint8_t in_view;
        uint8_t signal;
        size_t satellites; // blocks of 4 fields (also empty ones)
    };

    bool parse_gsv_header(const fields_t &f, gsv_header_t &h)
    {
        // Type, count, number, in view; then 0 to 4 satellites of 4 fields and, since NMEA 4.10, the signal ID
        if (!is_type(f, "GSV") || f.count < 4)
            return false;
        const size_t rest = f.count - 4;
        if (rest % 4 > 1 || rest / 4 > 4)
            return false;
        int count = 0;
        int number = 0;
        int in_view = 0;
        if (!parse_number(f.field[1], &count) || !parse_number(f.field[2], &number) || !parse_number(f.field[3], &in_view) ||
            count < 1 || count > static_cast<int>(GNSS_SKY_MESSAGES) || number < 1 || number > count || in_view < 0 || in_view > UINT8_MAX)
            return false;
        h.message_count = static_cast<uint8_t>(count);
        h.message_number = static_cast<uint8_t>(number);
        h.in_view = static_cast<uint8_t>(in_view);
        h.satellites = rest / 4;
        h.signal = 0;
        return rest % 4 == 0 || parse_signal(f.field[f.count - 1], &h.signal);
    }

    // A group being received and its latest complete one: the numbers of their sentences
    struct assembly_t
    {
        char talker[3];
        uint8_t signal;
        uint8_t message_count;
        uint8_t in_view;
        uint8_t next; // message expected next, 0 = none (waits for message 1)
        uint8_t complete_count;
        uint8_t complete_in_view;
        uint32_t complete_ms;
        uint8_t building[GNSS_SKY_MESSAGES];
        uint8_t complete[GNSS_SKY_MESSAGES];
    };
    static_assert(GNSS_SKY_SENTENCES <= 256, "sentence numbers in 8 bits");

    struct work_t
    {
        assembly_t groups[GNSS_SKY_GROUPS];
        size_t group_count;
        fields_t fields;
        sentence_t sentence;
    };

    gnss_sky_satellite_t *find_satellite(gnss_sky_t &sky, char system, uint8_t number)
    {
        for (size_t i = 0; i < sky.satellite_count; ++i)
            if (sky.satellites[i].system == system && sky.satellites[i].number == number)
                return &sky.satellites[i];
        return nullptr;
    }

    // shared_numbers: set when a system other than GPS uses the numbers 1 to 32 (a GN GSA without system ID is ambiguous)
    void add_satellites(gnss_sky_t &sky, const fields_t &f, const gsv_header_t &h, bool &shared_numbers)
    {
        const char system = talker_system(f.field[0]);
        for (size_t s = 0; s < h.satellites; ++s)
        {
            const char *const *field = &f.field[4 + s * 4];
            int nmea_number = 0;
            char found_system = 0;
            uint8_t number = 0;
            if (!parse_number(field[0], &nmea_number) || nmea_number < 1 ||
                !gnss_sky_identify(system, static_cast<unsigned int>(nmea_number), &found_system, &number))
                continue; // an empty block, or a satellite the receiver has not identified yet
            if (nmea_number <= 32 && found_system != 'G')
                shared_numbers = true;

            gnss_sky_satellite_t *satellite = find_satellite(sky, found_system, number);
            if (satellite == nullptr)
            {
                if (sky.satellite_count == GNSS_SKY_SATELLITES)
                {
                    sky.truncated = true;
                    continue;
                }
                satellite = &sky.satellites[sky.satellite_count++];
                *satellite = gnss_sky_satellite_t{};
                satellite->system = found_system;
                satellite->number = number;
                satellite->elevation = GNSS_SKY_NO_ELEVATION;
                satellite->azimuth = GNSS_SKY_NO_AZIMUTH;
            }

            int value = 0;
            if (parse_number(field[1], &value) && value >= -90 && value <= 90)
                satellite->elevation = static_cast<int8_t>(value);
            if (parse_number(field[2], &value) && value >= 0 && value <= 360)
                satellite->azimuth = static_cast<int16_t>(value % 360);
            if (parse_number(field[3], &value) && value >= 1 && value <= 99) // 00: not tracked, as empty
            {
                gnss_sky_signal_t *signal = nullptr;
                for (size_t i = 0; i < satellite->signal_count; ++i)
                    if (satellite->signals[i].id == h.signal)
                        signal = &satellite->signals[i];
                if (signal == nullptr && satellite->signal_count < GNSS_SKY_SIGNALS)
                    signal = &satellite->signals[satellite->signal_count++];
                if (signal != nullptr)
                    *signal = {h.signal, static_cast<uint8_t>(value)};
                else
                    sky.truncated = true;
            }
        }
    }

    // ---- GSA: satellites used in the fix ----
    // Type, mode, fix type, 12 satellite numbers, PDOP, HDOP, VDOP and, since NMEA 4.10, the system ID
    static constexpr size_t GSA_NUMBERS = 12;
    static constexpr size_t GSA_SYSTEM_FIELD = 18;

    void add_used(gnss_sky_t &sky, const fields_t &f, bool shared_numbers, uint8_t (&listed)[128])
    {
        char system = talker_system(f.field[0]);
        if (f.count > GSA_SYSTEM_FIELD)
        {
            static const char systems[] = {0, 'G', 'R', 'E', 'C', 'J', 'I'};
            uint8_t id = 0;
            if (parse_signal(f.field[GSA_SYSTEM_FIELD], &id) && id >= 1 && id < sizeof(systems))
                system = systems[id];
        }
        uint8_t count = 0;
        for (size_t i = 0; i < GSA_NUMBERS; ++i)
        {
            int nmea_number = 0;
            if (!parse_number(f.field[3 + i], &nmea_number) || nmea_number < 1)
                continue;
            ++count;
            if (system == 0 && nmea_number <= 32 && shared_numbers)
                continue; // GN without a system ID: the number could belong to several systems
            char found_system = 0;
            uint8_t number = 0;
            if (!gnss_sky_identify(system, static_cast<unsigned int>(nmea_number), &found_system, &number))
                continue;
            gnss_sky_satellite_t *satellite = find_satellite(sky, found_system, number);
            if (satellite != nullptr)
                satellite->used = gnss_sky_used_t::yes;
        }
        // Of the latest sentence of the system: a full list may be cut (receivers list 12 at most)
        if (system != 0)
            listed[static_cast<size_t>(system)] = static_cast<uint8_t>(count + 1);
    }

    bool satellite_before(const gnss_sky_satellite_t &a, const gnss_sky_satellite_t &b)
    {
        static const char order[] = "GRECJIS";
        const size_t rank_a = static_cast<size_t>(strchr(order, a.system) - order);
        const size_t rank_b = static_cast<size_t>(strchr(order, b.system) - order);
        return rank_a != rank_b ? rank_a < rank_b : a.number < b.number;
    }
}

// ---- Reader task ----
void gnss_sky_note(const char *sentence, bool gsv, uint32_t now_ms)
{
    if (gsv)
    {
        s_last_gsv_ms.store(now_ms, std::memory_order_relaxed);
        s_gsv_seen.store(true, std::memory_order_relaxed);
    }
    uint32_t until_ms = s_open_until_ms.load(std::memory_order_acquire);
    if (until_ms == 0)
        return;
    if (at_or_after(now_ms, until_ms))
    {
        // The page is closed (unless it asked again at this moment: then the new time stays)
        s_open_until_ms.compare_exchange_strong(until_ms, 0, std::memory_order_relaxed);
        return;
    }
    slot_t *ring = s_ring.load(std::memory_order_acquire);
    const size_t length = strnlen(sentence, GNSS_SKY_TEXT_SIZE);
    if (ring == nullptr || length >= GNSS_SKY_TEXT_SIZE)
        return; // its group stays incomplete

    const uint32_t head = s_head.load(std::memory_order_relaxed);
    slot_t &slot = ring[head % GNSS_SKY_SENTENCES];
    slot.seq.store(0, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    slot.rx_ms.store(now_ms, std::memory_order_relaxed);
    for (size_t offset = 0, w = 0; offset <= length; offset += 4, ++w)
    {
        uint32_t word = 0; // the rest of the last word is the NUL
        memcpy(&word, sentence + offset, std::min<size_t>(4, length - offset));
        slot.words[w].store(word, std::memory_order_relaxed);
    }
    slot.seq.store(head + 1, std::memory_order_release);
    s_head.store(head + 1, std::memory_order_release);
}

// ---- Web server task ----
bool gnss_sky_open(uint32_t now_ms)
{
    if (s_ring.load(std::memory_order_relaxed) == nullptr)
    {
        auto *ring = static_cast<slot_t *>(calloc(GNSS_SKY_SENTENCES, sizeof(slot_t)));
        if (ring == nullptr)
            return false;
        s_ring.store(ring, std::memory_order_release);
    }
    const uint32_t until_ms = s_open_until_ms.load(std::memory_order_relaxed);
    if (until_ms == 0 || at_or_after(now_ms, until_ms))
    {
        // A new recording: what is left of the last one does not count
        s_start_head = s_head.load(std::memory_order_acquire);
        s_start_ms = now_ms;
    }
    s_open_until_ms.store(std::max<uint32_t>(now_ms + GNSS_SKY_OPEN_MS, 1), std::memory_order_release);
    return true;
}

// One pass over the ring. false: the reader task has overwritten sentences that are needed
static bool build_once(const slot_t *ring, uint32_t now_ms, gnss_sky_t *sky, work_t *work)
{
    *sky = gnss_sky_t{};
    sky->state = gnss_sky_state_t::incomplete;
    memset(work, 0, sizeof(*work));
    fields_t &f = work->fields;
    sentence_t &sentence = work->sentence;
    // The sentences since the last start that are still there, oldest first: numbers first to first + count - 1
    const uint32_t head = s_head.load(std::memory_order_acquire);
    const uint32_t count = std::min<uint32_t>(head - s_start_head, GNSS_SKY_SENTENCES);
    const uint32_t first = head - count;

    // The latest complete group of each talker and signal: messages 1 to n one after the other, with the same numbers
    uint32_t gsa_ms = 0;
    uint32_t gsa_last = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        if (!read_sentence(ring, first + i, sentence))
        {
            if (i >= GNSS_SKY_SENTENCES / 4)
                return false; // too many are gone: whole groups could be missing
            continue; // one of the oldest, overwritten since
        }
        if (!split(sentence.text, f))
            continue;
        if (is_type(f, "GSA"))
        {
            gsa_ms = sentence.rx_ms;
            gsa_last = i;
            sky->used_reported = age_of(now_ms, gsa_ms) <= GNSS_SKY_EXPIRY_MS;
            continue;
        }
        gsv_header_t h{};
        if (!parse_gsv_header(f, h))
            continue;
        assembly_t *group = nullptr;
        for (size_t g = 0; g < work->group_count && group == nullptr; ++g)
            if (strncmp(work->groups[g].talker, f.field[0], 2) == 0 && work->groups[g].signal == h.signal)
                group = &work->groups[g];
        if (group == nullptr)
        {
            if (work->group_count == GNSS_SKY_GROUPS)
            {
                sky->truncated = true;
                continue;
            }
            group = &work->groups[work->group_count++];
            memcpy(group->talker, f.field[0], 2);
            group->signal = h.signal;
        }
        if (h.message_number == 1)
        {
            group->message_count = h.message_count;
            group->in_view = h.in_view;
        }
        else if (group->next != h.message_number || group->message_count != h.message_count || group->in_view != h.in_view)
        {
            group->next = 0; // a sentence is missing or doubled: this group does not count, the last complete one stays
            continue;
        }
        group->building[h.message_number - 1] = static_cast<uint8_t>(i);
        group->next = static_cast<uint8_t>(h.message_number + 1);
        if (h.message_number == h.message_count)
        {
            group->next = 0;
            group->complete_count = h.message_count;
            group->complete_in_view = h.in_view;
            group->complete_ms = sentence.rx_ms;
            memcpy(group->complete, group->building, sizeof(group->complete));
        }
    }

    const auto counts = [now_ms](const assembly_t &group)
    { return group.complete_count != 0 && age_of(now_ms, group.complete_ms) <= GNSS_SKY_EXPIRY_MS; };
    // GN (all systems) only without groups of single systems, as the satellite count of gnss_nmea.cpp
    bool single_system = false;
    for (size_t g = 0; g < work->group_count; ++g)
        single_system = single_system || (counts(work->groups[g]) && strcmp(work->groups[g].talker, "GN") != 0);

    bool shared_numbers = false;
    for (size_t g = 0; g < work->group_count; ++g)
    {
        const assembly_t &group = work->groups[g];
        if (!counts(group) || (single_system && strcmp(group.talker, "GN") == 0))
            continue;
        const uint32_t age_ms = age_of(now_ms, group.complete_ms);
        sky->age_ms = sky->group_count == 0 ? age_ms : std::min(sky->age_ms, age_ms);
        sky->state = gnss_sky_state_t::ok;
        gnss_sky_group_t &shown = sky->groups[sky->group_count++];
        memcpy(shown.talker, group.talker, sizeof(shown.talker));
        shown.signal = group.signal;
        shown.in_view = group.complete_in_view;
        for (size_t m = 0; m < group.complete_count; ++m)
        {
            gsv_header_t h{};
            if (!read_sentence(ring, first + group.complete[m], sentence))
                return false;
            if (split(sentence.text, f) && parse_gsv_header(f, h))
                add_satellites(*sky, f, h, shared_numbers);
        }
    }

    // The latest set of GSA sentences (one or more per system)
    if (sky->used_reported)
    {
        // The sentences are in the order of their times: back from the latest one to the first of its set
        uint32_t gsa_first = gsa_last;
        while (gsa_first > 0)
        {
            if (!read_sentence(ring, first + gsa_first - 1, sentence))
                return false;
            if (gsa_ms - sentence.rx_ms > GNSS_SKY_GSA_SET_MS)
                break;
            --gsa_first;
        }
        uint8_t listed[128] = {}; // by system letter: satellites in its latest sentence + 1
        for (uint32_t i = gsa_first; i <= gsa_last; ++i)
        {
            if (!read_sentence(ring, first + i, sentence))
                return false;
            if (split(sentence.text, f) && is_type(f, "GSA") && f.count >= GSA_SYSTEM_FIELD - 3)
                add_used(*sky, f, shared_numbers, listed);
        }
        for (size_t i = 0; i < sky->satellite_count; ++i)
        {
            gnss_sky_satellite_t &satellite = sky->satellites[i];
            const uint8_t list = listed[static_cast<size_t>(satellite.system)];
            if (satellite.used == gnss_sky_used_t::unknown && list != 0 && list <= GSA_NUMBERS)
                satellite.used = gnss_sky_used_t::no;
        }
    }
    std::sort(sky->satellites, sky->satellites + sky->satellite_count, satellite_before);
    return true;
}

bool gnss_sky_build(uint32_t now_ms, gnss_sky_t *sky)
{
    *sky = gnss_sky_t{};
    sky->state = gnss_sky_state_t::incomplete;
    const slot_t *ring = s_ring.load(std::memory_order_relaxed);
    if (ring == nullptr)
        return true; // never opened
    work_t *work = static_cast<work_t *>(malloc(sizeof(work_t)));
    if (work == nullptr)
        return false;
    // The ring holds seconds and a pass takes a few ms, so a second one is rare
    bool built = false;
    for (int tries = 0; tries < 5 && !built; ++tries)
        built = build_once(ring, now_ms, sky, work);
    free(work);
    return built;
}

void gnss_sky_judge(uint32_t now_ms, gnss_sky_t *sky)
{
    const uint32_t recorded_ms = now_ms - s_start_ms;
    if (sky->state == gnss_sky_state_t::ok)
    {
        if (recorded_ms < GNSS_SKY_FIRST_MS)
            sky->state = gnss_sky_state_t::waiting; // some groups of the first second are still missing
        return;
    }
    const bool gsv = s_gsv_seen.load(std::memory_order_relaxed) &&
                     age_of(now_ms, s_last_gsv_ms.load(std::memory_order_relaxed)) <= GNSS_SKY_EXPIRY_MS;
    if (!gsv)
        sky->state = now_ms < GNSS_SKY_START_MS ? gnss_sky_state_t::waiting : gnss_sky_state_t::no_gsv;
    else
        sky->state = recorded_ms < GNSS_SKY_START_MS ? gnss_sky_state_t::waiting : gnss_sky_state_t::incomplete;
}

size_t gnss_sky_json_size(const gnss_sky_t &sky)
{
    // The longest text of each part (host test: the longest answer fits, and with little to spare)
    static constexpr size_t frame = sizeof("{\"state\":\"incomplete\",\"age_ms\":4294967295,\"used_reported\":false,\"truncated\":false,\"groups\":[],\"satellites\":[]}");
    static constexpr size_t group = sizeof("{\"talker\":\"GP\",\"signal\":\"L1 P(Y)\",\"in_view\":255},") - 1;
    static constexpr size_t satellite = sizeof("{\"sys\":\"S\",\"nr\":255,\"el\":-90,\"az\":359,\"used\":false,\"cn0\":[]},") - 1;
    static constexpr size_t signal = sizeof("[\"L1 P(Y)\",255],") - 1;
    size_t size = frame + sky.group_count * group + sky.satellite_count * satellite;
    for (size_t i = 0; i < sky.satellite_count; ++i)
        size += sky.satellites[i].signal_count * signal;
    return size;
}

bool gnss_sky_json(const gnss_sky_t &sky, char *text, size_t text_size)
{
    static const char *const states[] = {"ok", "waiting", "no_gsv", "incomplete"};
    json_writer json(text, text_size);
    json.begin_object();
    json.member("state", states[static_cast<size_t>(sky.state)]);
    if (sky.state == gnss_sky_state_t::ok)
    {
        json.member_number("age_ms", sky.age_ms);
        json.member_bool("used_reported", sky.used_reported);
        json.member_bool("truncated", sky.truncated);
        json.key("groups");
        json.begin_array();
        for (size_t i = 0; i < sky.group_count; ++i)
        {
            const gnss_sky_group_t &group = sky.groups[i];
            json.begin_object();
            json.member("talker", group.talker);
            json.member("signal", gnss_sky_signal_name(talker_system(group.talker), group.signal));
            json.member_number("in_view", group.in_view);
            json.end_object();
        }
        json.end_array();
        json.key("satellites");
        json.begin_array();
        for (size_t i = 0; i < sky.satellite_count; ++i)
        {
            const gnss_sky_satellite_t &satellite = sky.satellites[i];
            const char system[2] = {satellite.system, '\0'};
            json.begin_object();
            json.member("sys", system);
            json.member_number("nr", satellite.number);
            if (satellite.elevation != GNSS_SKY_NO_ELEVATION)
                json.member_number("el", satellite.elevation);
            if (satellite.azimuth != GNSS_SKY_NO_AZIMUTH)
                json.member_number("az", satellite.azimuth);
            if (satellite.used != gnss_sky_used_t::unknown)
                json.member_bool("used", satellite.used == gnss_sky_used_t::yes);
            json.key("cn0");
            json.begin_array();
            for (size_t s = 0; s < satellite.signal_count; ++s)
            {
                json.begin_array();
                json.string(gnss_sky_signal_name(satellite.system, satellite.signals[s].id));
                json.number(satellite.signals[s].cn0);
                json.end_array();
            }
            json.end_array();
            json.end_object();
        }
        json.end_array();
    }
    json.end_object();
    return json.ok();
}

// Number ranges of NMEA 0183 4.11 and the extended ranges in use (u-blox: SBAS 120 to 158, QZSS 193 to 202, Galileo
// 301 to 336, BeiDou 401 to 463)
bool gnss_sky_identify(char system, unsigned int n, char *found_system, uint8_t *number)
{
    const auto found = [&](char letter, unsigned int value)
    {
        *found_system = letter;
        *number = static_cast<uint8_t>(value);
        return true;
    };
    // The own numbers of the system of the talker
    if (system == 'E' && n >= 1 && n <= 36)
        return found('E', n);
    if (system == 'C' && n >= 1 && n <= 64)
        return found('C', n);
    if (system == 'C' && n >= 201 && n <= 264)
        return found('C', n - 200);
    if (system == 'J' && n >= 1 && n <= 10)
        return found('J', n);
    if (system == 'I' && n >= 1 && n <= 32)
        return found('I', n);
    if (system == 'R' && n >= 1 && n <= 32)
        return found('R', n);
    // The numbers that name a system themselves
    if ((system == 'G' || system == 0) && n >= 1 && n <= 32)
        return found('G', n);
    if (system != 'C' && system != 'J' && system != 'I' && n >= 33 && n <= 64)
        return found('S', n + 87);
    if (n >= 65 && n <= 99 && (system == 'R' || system == 'G' || system == 0))
        return found('R', n - 64);
    if (n >= 120 && n <= 158)
        return found('S', n);
    if (n >= 193 && n <= 202)
        return found('J', n - 192);
    if (n >= 301 && n <= 336)
        return found('E', n - 300);
    if (n >= 401 && n <= 464)
        return found('C', n - 400);
    return false;
}

const char *gnss_sky_signal_name(char system, uint8_t id)
{
    static const char *const gps[] = {"L1 C/A", "L1 P(Y)", "L1 M", "L2 P(Y)", "L2C-M", "L2C-L", "L5-I", "L5-Q"};
    static const char *const glonass[] = {"G1 C/A", "G1 P", "G2 C/A", "G2 P"};
    static const char *const galileo[] = {"E5a", "E5b", "E5a+b", "E6-A", "E6-BC", "L1-A", "E1"};
    static const char *const beidou[] = {"B1I", "B1Q", "B1C", "B1A", "B2a", "B2b", "B2a+b", "B3I", "B3Q", "B3A", "B2I", "B2Q"};
    static const char *const qzss[] = {"L1 C/A", "L1C-D", "L1C-P", "L1S", "L2C-M", "L2C-L", "L5-I", "L5-Q", "L6D", "L6E"};
    static const char *const navic[] = {"L5 SPS", "S SPS", "L5 RS", "S RS", "L1 SPS"};
    const auto name = [id](const char *const *names, size_t count) -> const char *
    { return id == 0 ? "" : id <= count ? names[id - 1] : "?"; };
    switch (system)
    {
    case 'G':
    case 'S':
        return name(gps, 8);
    case 'R':
        return name(glonass, 4);
    case 'E':
        return name(galileo, 7);
    case 'C':
        return name(beidou, 12);
    case 'J':
        return name(qzss, 10);
    case 'I':
        return name(navic, 5);
    default:
        return id == 0 ? "" : "?";
    }
}
