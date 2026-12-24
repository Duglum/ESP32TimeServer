// ESP32 Time Server - host tests
// The sky view of the web page (main/custom/gnss_sky.cpp): GSV and GSA sentences through the UART reader, the groups,
// the satellites merged from their signals, the states and the JSON text. All positions are invented.
// Built twice by run_tests.ps1: as a test program (main) and, with HOST_FUZZ, as a libFuzzer target.

#include "gnss_nmea.h"
#include "gnss_sky.h"
#include "gnss_uart.h"
#include "host_hooks.h"
#include "host_stubs.h"

#include <algorithm>
#include <atomic>
#include <cJSON.h>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace
{
    std::string nmea(const std::string &body)
    {
        uint8_t checksum = 0;
        for (char c : body)
            checksum ^= static_cast<uint8_t>(c);
        char tail[8];
        std::snprintf(tail, sizeof(tail), "*%02X\r\n", checksum);
        return "$" + body + tail;
    }

    uint32_t now_ms()
    {
        return static_cast<uint32_t>(host_now_us / 1000);
    }

    void feed(const std::string &text)
    {
        host_gnss_uart_feed(reinterpret_cast<const uint8_t *>(text.data()), text.size(), 1);
    }

    // One second of a receiver like the one of the test board (9 groups: GPS 1 / 8, QZSS 1 / 8 empty, BeiDou 1 / 3 / 5,
    // Galileo 7 / 1; GSV before RMC), with invented satellites
    std::vector<std::string> nine_groups()
    {
        return {
            nmea("GPGSV,3,1,09,02,68,291,44,05,41,122,39,07,17,048,31,11,23,254,35,1"),
            nmea("GPGSV,3,2,09,13,55,077,42,15,09,190,28,20,33,310,37,29,71,010,46,1"),
            nmea("GPGSV,3,3,09,30,12,140,,1"),
            nmea("GPGSV,1,1,03,05,41,122,43,11,23,254,38,30,12,140,33,8"),
            nmea("GQGSV,1,1,00,1"),
            nmea("GQGSV,1,1,00,8"),
            nmea("GBGSV,3,1,10,06,35,085,33,09,28,066,31,16,37,081,34,19,61,200,41,1"),
            nmea("GBGSV,3,2,10,20,18,300,30,22,44,170,38,36,52,240,40,39,30,110,35,1"),
            nmea("GBGSV,3,3,10,45,21,020,29,46,08,350,27,1"),
            nmea("GBGSV,2,1,07,19,61,200,42,20,18,300,31,22,44,170,39,36,52,240,41,3"),
            nmea("GBGSV,2,2,07,39,30,110,36,45,21,020,30,46,08,350,,3"),
            nmea("GBGSV,2,1,07,19,61,200,45,20,18,300,33,22,44,170,42,36,52,240,44,5"),
            nmea("GBGSV,2,2,07,39,30,110,38,45,21,020,32,46,08,350,28,5"),
            nmea("GAGSV,2,1,08,02,47,060,37,07,26,118,33,10,14,215,29,11,63,150,41,7"),
            nmea("GAGSV,2,2,08,12,05,330,24,24,39,285,36,25,75,033,43,31,,,30,7"),
            nmea("GAGSV,2,1,06,02,47,060,40,07,26,118,36,11,63,150,44,24,39,285,38,1"),
            nmea("GAGSV,2,2,06,25,75,033,46,31,,,34,1"),
        };
    }

    std::string join(const std::vector<std::string> &sentences)
    {
        std::string text;
        for (const std::string &sentence : sentences)
            text += sentence;
        return text;
    }

    gnss_sky_t s_sky;
    char s_text[18 * 1024];

    // As the handler of GET /api/sky
    const gnss_sky_t &look()
    {
        CHECK(gnss_sky_open(now_ms()));
        CHECK(gnss_sky_build(now_ms(), &s_sky));
        gnss_sky_judge(now_ms(), &s_sky);
        CHECK(gnss_sky_json_size(s_sky) <= sizeof(s_text));
        CHECK(gnss_sky_json(s_sky, s_text, gnss_sky_json_size(s_sky))); // the room it asks for is always enough
        return s_sky;
    }

    const gnss_sky_satellite_t *find(char system, int number)
    {
        const gnss_sky_satellite_t *found = nullptr;
        for (size_t i = 0; i < s_sky.satellite_count; ++i)
            if (s_sky.satellites[i].system == system && s_sky.satellites[i].number == number)
            {
                CHECK(found == nullptr); // each satellite once
                found = &s_sky.satellites[i];
            }
        return found;
    }

    int cn0(const gnss_sky_satellite_t *satellite, int signal)
    {
        if (satellite != nullptr)
            for (size_t i = 0; i < satellite->signal_count; ++i)
                if (satellite->signals[i].id == signal)
                    return satellite->signals[i].cn0;
        return -1;
    }

    void start(bool open = true)
    {
        host_now_us += 60000000; // the recording of an earlier test has ended, its sentences do not count
        host_gnss_uart_reset(true);
        gnss_nmea_init(gnss_nmea_config_t{nullptr, nullptr});
        if (open)
        {
            CHECK(gnss_sky_open(now_ms()));
            host_now_us += 3000000; // past the first whole seconds
        }
    }

    void test_nine_groups()
    {
        start();
        const std::vector<std::string> second = nine_groups();
        feed(join(second));
        look();
        CHECK(s_sky.state == gnss_sky_state_t::ok);
        CHECK_EQ(s_sky.group_count, 9);
        CHECK_EQ(s_sky.satellite_count, 9 + 10 + 8);
        CHECK(!s_sky.truncated);
        CHECK(!s_sky.used_reported);
        CHECK_EQ(s_sky.age_ms, 0);
        const gnss_sky_satellite_t *g5 = find('G', 5);
        CHECK(g5 != nullptr && g5->elevation == 41 && g5->azimuth == 122 && g5->signal_count == 2 && g5->used == gnss_sky_used_t::unknown);
        CHECK_EQ(cn0(g5, 1), 39);
        CHECK_EQ(cn0(g5, 8), 43);
        CHECK_EQ(cn0(find('G', 30), 1), -1); // empty in L1, not 0
        CHECK_EQ(cn0(find('G', 30), 8), 33);
        const gnss_sky_satellite_t *c36 = find('C', 36);
        CHECK(c36 != nullptr && c36->signal_count == 3);
        CHECK_EQ(cn0(c36, 5), 44);
        const gnss_sky_satellite_t *e31 = find('E', 31);
        CHECK(e31 != nullptr && e31->elevation == GNSS_SKY_NO_ELEVATION && e31->azimuth == GNSS_SKY_NO_AZIMUTH);
        CHECK_EQ(cn0(e31, 7), 30);
        CHECK_EQ(cn0(e31, 1), 34);
        // GPS, GLONASS, Galileo, BeiDou, QZSS, NavIC, SBAS; numbers rising
        CHECK_EQ(s_sky.satellites[0].system, 'G');
        CHECK_EQ(s_sky.satellites[9].system, 'E');
        CHECK_EQ(s_sky.satellites[17].system, 'C');
        CHECK(s_sky.satellites[0].number == 2 && s_sky.satellites[8].number == 30);

        // The JSON: unknown values are missing, not 0
        cJSON *root = cJSON_Parse(s_text);
        CHECK(root != nullptr);
        CHECK_EQ(cJSON_GetArraySize(cJSON_GetObjectItem(root, "satellites")), 27);
        CHECK_EQ(cJSON_GetArraySize(cJSON_GetObjectItem(root, "groups")), 9);
        const cJSON *item = nullptr;
        cJSON_ArrayForEach(item, cJSON_GetObjectItem(root, "satellites"))
        {
            const bool no_position = std::string(cJSON_GetObjectItem(item, "sys")->valuestring) == "E" && cJSON_GetObjectItem(item, "nr")->valueint == 31;
            CHECK((cJSON_GetObjectItem(item, "el") == nullptr) == no_position);
            CHECK((cJSON_GetObjectItem(item, "az") == nullptr) == no_position);
            CHECK(cJSON_GetObjectItem(item, "used") == nullptr);
        }
        CHECK(std::strstr(s_text, "[\"L5-Q\",43]") != nullptr);
        CHECK(std::strstr(s_text, "[\"E5a\",34]") != nullptr);
        cJSON_Delete(root);
        CHECK(std::strlen(s_text) < 4096);

        // 100 further seconds: the ring wraps many times, always the whole sky
        for (int i = 0; i < 100; ++i)
        {
            host_now_us += 1000000;
            for (size_t k = 0; k < second.size(); ++k)
            {
                feed(second[k]);
                look();
                CHECK_EQ(s_sky.satellite_count, 27);
                CHECK_EQ(s_sky.group_count, 9);
            }
        }
    }

    void test_states()
    {
        start(false);
        look();
        CHECK(s_sky.state == gnss_sky_state_t::no_gsv); // nothing for a minute
        CHECK(std::strcmp(s_text, "{\"state\":\"no_gsv\"}") == 0);
        feed(join(nine_groups()));
        look();
        CHECK(s_sky.state == gnss_sky_state_t::waiting); // the first whole second
        host_now_us += 3000000;
        look();
        CHECK(s_sky.state == gnss_sky_state_t::ok);
        CHECK_EQ(s_sky.age_ms, 3000);
        host_now_us += 7000000;
        look();
        CHECK(s_sky.state == gnss_sky_state_t::ok && s_sky.age_ms == 10000);
        host_now_us += 1000; // expired
        look();
        CHECK(s_sky.state == gnss_sky_state_t::no_gsv);
        CHECK_EQ(s_sky.satellite_count, 0);

        // Closed: sentences are not recorded (only their arrival is noted), and an old recording does not come back
        start();
        feed(nmea("GPGSV,1,1,01,05,45,120,38,1"));
        host_now_us += 16000000;
        feed(nmea("GPGSV,1,1,01,06,45,120,38,1"));
        look();
        CHECK(s_sky.state == gnss_sky_state_t::waiting);
        CHECK_EQ(s_sky.satellite_count, 0);

        // GSV arrives, but never a complete group
        start();
        for (int i = 0; i < 20; ++i)
        {
            feed(nmea("GPGSV,2,1,08,05,45,120,38,06,45,120,38,07,45,120,38,08,45,120,38,1"));
            look();
            host_now_us += 1000000;
            CHECK(s_sky.state == (i < 12 ? gnss_sky_state_t::waiting : gnss_sky_state_t::incomplete));
        }

        // A receiver without satellites (antenna off): an empty sky, not "no GSV"
        start();
        feed(nmea("GPGSV,1,1,00") + nmea("GLGSV,1,1,00,1"));
        look();
        CHECK(s_sky.state == gnss_sky_state_t::ok && s_sky.satellite_count == 0 && s_sky.group_count == 2);

        // One group stops: it expires after 10 s, the others stay
        start();
        feed(nmea("GPGSV,1,1,01,05,45,120,38,1") + nmea("GLGSV,1,1,01,70,45,120,38,1"));
        for (int i = 0; i < 11; ++i)
        {
            host_now_us += 1000000;
            feed(nmea("GPGSV,1,1,01,05,45,120,38,1"));
            look();
            CHECK_EQ(s_sky.satellite_count, i < 10 ? 2 : 1);
        }

        // The millisecond clock (32 bits) wraps after 49 days
        start(false);
        host_now_us = ((1LL << 32) - 2000) * 1000;
        look();
        host_now_us += 1500000;
        feed(nmea("GPGSV,1,1,01,05,45,120,38,1"));
        host_now_us += 1500000;
        look();
        CHECK(s_sky.state == gnss_sky_state_t::ok && s_sky.age_ms == 1500 && s_sky.satellite_count == 1);
    }

    void test_malformed()
    {
        const std::string a1 = "GPGSV,2,1,06,01,10,010,31,02,20,020,32,03,30,030,33,04,40,040,34,1";
        const std::string a2 = "GPGSV,2,2,06,05,50,050,35,06,60,060,36,1";
        const auto satellites = [&](const std::string &text)
        {
            start();
            feed(nmea("GLGSV,1,1,01,70,45,120,38,1") + text); // another group that has to stay
            look();
            CHECK(find('R', 6) != nullptr);
            return static_cast<int>(s_sky.satellite_count) - 1;
        };
        CHECK_EQ(satellites(nmea(a1) + nmea(a2)), 6);
        // A sentence with a wrong checksum, cut, missing, doubled, in the wrong order, of another count: not published
        std::string bad = nmea(a2);
        bad[12] = '9';
        CHECK_EQ(satellites(nmea(a1) + bad), 0);
        CHECK_EQ(satellites(nmea(a1) + nmea(a2).substr(0, 30) + "\r\n"), 0);
        CHECK_EQ(satellites(nmea(a1)), 0);
        CHECK_EQ(satellites(nmea(a2)), 0);
        CHECK_EQ(satellites(nmea(a2) + nmea(a1)), 0);
        CHECK_EQ(satellites(nmea(a1) + nmea("GPGSV,3,2,06,05,50,050,35,06,60,060,36,1")), 0);
        CHECK_EQ(satellites(nmea(a1) + nmea("GPGSV,2,2,07,05,50,050,35,06,60,060,36,1")), 0);
        CHECK_EQ(satellites(nmea(a1) + nmea("GPGSV,2,2,06,05,50,050,35,06,60,060,36,8")), 0);
        CHECK_EQ(satellites(nmea("GPGSV,3,1,09,01,1,1,1,1") + nmea("GPGSV,3,3,09,02,1,1,1,1")), 0);
        CHECK_EQ(satellites(nmea("GPGSV,2,1,05,01,1,1,1,1") + nmea("GPGSV,2,1,05,01,1,1,1,1") + nmea("GPGSV,2,2,05,02,1,1,1,1")), 2); // started again
        CHECK_EQ(satellites(nmea("GPGSV,3,1,09,01,1,1,1,1") + nmea("GPGSV,3,2,09,02,1,1,1,1") + nmea("GPGSV,3,2,09,02,1,1,1,1") + nmea("GPGSV,3,3,09,03,1,1,1,1")), 0);
        // After a broken group the last complete one stays, the next complete one replaces it
        CHECK_EQ(satellites(nmea(a1) + nmea(a2) + nmea(a1) + bad), 6);
        CHECK_EQ(satellites(nmea(a1) + nmea(a2) + nmea("GPGSV,1,1,01,09,1,1,1,1")), 1);
        // Groups between the sentences of another one
        CHECK_EQ(satellites(nmea(a1) + nmea("GPGSV,1,1,01,05,50,050,41,8") + nmea(a2)), 6);
        // Numbers that no receiver sends: the header is refused
        for (const char *header : {"0,1,01", "1,0,01", "1,2,01", "17,1,01", "1,1,", "1,1,256", "a,1,01", "1,1,-1", "1,1,1000", ",,"})
            CHECK_EQ(satellites(nmea(std::string("GPGSV,") + header + ",05,50,050,35,1")), 0);
        // Fields that do not make whole satellites, more than four satellites, too many fields, a wrong signal ID
        CHECK_EQ(satellites(nmea("GPGSV,1,1,01,05,50,050")), 0);
        CHECK_EQ(satellites(nmea("GPGSV,1,1,01,05,50")), 0);
        CHECK_EQ(satellites(nmea("GPGSV,1,1,05,1,1,1,1,2,1,1,1,3,1,1,1,4,1,1,1,5,1,1,1,1")), 0);
        CHECK_EQ(satellites(nmea("GPGSV" + std::string(60, ','))), 0);
        CHECK_EQ(satellites(nmea("GPGSV,1,1,01,05,50,050,35,G")), 0);
        CHECK_EQ(satellites(nmea("GPGSV,1,1,01,05,50,050,35,111")), 0);
        CHECK_EQ(satellites(nmea("GPGSV,1,1,01")), 0);
        CHECK_EQ(satellites(nmea("GPGSV")), 0);
        // Longer than a sentence can be (the ring keeps 91 characters, the reader 127)
        CHECK_EQ(satellites(nmea("GPGSV,1,1,04,001,00050,00050,00035,002,00050,00050,00035,003,00050,00050,00035,004,00050,00050,00035,1")), 0);
        CHECK_EQ(satellites(nmea("GPGSV,1,1,01," + std::string(200, '0'))), 0);
        // Padded with empty satellites, without a signal ID, a signal ID 0 and 01
        CHECK_EQ(satellites(nmea("GPGSV,1,1,01,05,50,050,35,,,,,,,,,,,,")), 1);
        CHECK_EQ(satellites(nmea("GPGSV,1,1,01,05,50,050,35")), 1);
        CHECK_EQ(cn0(find('G', 5), 0), 35);
        CHECK(std::strstr(s_text, "[[\"\",35]]") != nullptr);
        CHECK_EQ(satellites(nmea("GPGSV,1,1,01,05,50,050,35,01")), 1);
        CHECK_EQ(cn0(find('G', 5), 1), 35);
        // Values out of range or missing are unknown
        CHECK_EQ(satellites(nmea("GPGSV,1,1,04,01,91,361,100,02,-5,360,00,03,0,0,1,04,x,-1,3x,1")), 4);
        const gnss_sky_satellite_t *s = find('G', 1);
        CHECK(s->elevation == GNSS_SKY_NO_ELEVATION && s->azimuth == GNSS_SKY_NO_AZIMUTH && s->signal_count == 0);
        s = find('G', 2);
        CHECK(s->elevation == -5 && s->azimuth == 0 && s->signal_count == 0); // C/N0 00: not tracked
        s = find('G', 3);
        CHECK(s->elevation == 0 && s->azimuth == 0 && cn0(s, 1) == 1);
        s = find('G', 4);
        CHECK(s->elevation == GNSS_SKY_NO_ELEVATION && s->azimuth == GNSS_SKY_NO_AZIMUTH && s->signal_count == 0);
        CHECK_EQ(satellites(nmea("GPGSV,1,1,01,05,50.5,050.9,35.7,1")), 1);
        CHECK(find('G', 5)->elevation == 50 && find('G', 5)->azimuth == 50 && cn0(find('G', 5), 1) == 35);
        // The same satellite twice in a group: once
        CHECK_EQ(satellites(nmea("GPGSV,1,1,02,05,50,050,35,05,50,050,36,1")), 1);
        CHECK(find('G', 5)->signal_count == 1 && cn0(find('G', 5), 1) == 36);
    }

    void test_numbering()
    {
        const auto id = [](char system, unsigned int number) -> std::string
        {
            char found = 0;
            uint8_t value = 0;
            return gnss_sky_identify(system, number, &found, &value) ? found + std::to_string(value) : "";
        };
        CHECK(id('G', 1) == "G1" && id('G', 32) == "G32" && id('G', 33) == "S120" && id('G', 64) == "S151");
        CHECK(id('G', 65) == "R1" && id('G', 120) == "S120" && id('G', 158) == "S158" && id('G', 193) == "J1");
        CHECK(id('R', 65) == "R1" && id('R', 88) == "R24" && id('R', 99) == "R35" && id('R', 5) == "R5" && id('R', 40) == "S127");
        CHECK(id('E', 1) == "E1" && id('E', 36) == "E36" && id('E', 301) == "E1" && id('E', 336) == "E36" && id('E', 37) == "S124");
        CHECK(id('C', 1) == "C1" && id('C', 46) == "C46" && id('C', 63) == "C63" && id('C', 401) == "C1" && id('C', 463) == "C63" && id('C', 201) == "C1");
        CHECK(id('J', 1) == "J1" && id('J', 193) == "J1" && id('J', 202) == "J10" && id('I', 1) == "I1" && id('I', 14) == "I14");
        CHECK(id(0, 7) == "G7" && id(0, 46) == "S133" && id(0, 70) == "R6" && id(0, 195) == "J3" && id(0, 311) == "E11" && id(0, 420) == "C20");
        for (char system : {'G', 'R', 'E', 'C', 'J', 'I', '\0'})
        {
            CHECK(id(system, 0).empty() && id(system, 999).empty());
            CHECK(system == 'C' || id(system, 255).empty()); // u-blox: GLONASS satellite not identified yet
            CHECK(id(system, 110).empty());
            for (unsigned int n = 0; n < 1000; ++n)
            {
                const std::string text = id(system, n);
                CHECK(text.empty() || (std::strchr("GRECJIS", text[0]) != nullptr && std::stoi(text.substr(1)) >= 1 && std::stoi(text.substr(1)) <= 158));
            }
        }

        CHECK_EQ(std::strcmp(gnss_sky_signal_name('G', 1), "L1 C/A"), 0);
        CHECK_EQ(std::strcmp(gnss_sky_signal_name('G', 8), "L5-Q"), 0);
        CHECK_EQ(std::strcmp(gnss_sky_signal_name('G', 9), "?"), 0);
        CHECK_EQ(std::strcmp(gnss_sky_signal_name('E', 7), "E1"), 0);
        CHECK_EQ(std::strcmp(gnss_sky_signal_name('C', 5), "B2a"), 0);
        CHECK_EQ(std::strcmp(gnss_sky_signal_name('C', 0xB), "B2I"), 0);
        CHECK_EQ(std::strcmp(gnss_sky_signal_name('R', 0), ""), 0);
        CHECK_EQ(std::strcmp(gnss_sky_signal_name('?', 1), "?"), 0);

        // GN groups: by the number ranges, and only without groups of single systems
        start();
        feed(nmea("GNGSV,1,1,04,07,50,050,35,46,50,050,36,70,50,050,37,311,50,050,38,1"));
        look();
        CHECK(s_sky.satellite_count == 4 && find('G', 7) && find('S', 133) && find('R', 6) && find('E', 11));
        feed(nmea("GPGSV,1,1,01,08,50,050,35,1"));
        look();
        CHECK(s_sky.satellite_count == 1 && find('G', 8) && s_sky.group_count == 1);
        // The same number in three systems, and SBAS from the talkers of two
        start();
        feed(nmea("GPGSV,1,1,02,07,50,050,35,36,20,200,33,1") + nmea("GAGSV,1,1,01,07,51,051,36,7") + nmea("GBGSV,1,1,01,07,52,052,37,1") +
             nmea("GQGSV,1,1,01,193,53,053,38,1") + nmea("GQGSV,1,1,01,01,53,053,39,8") + nmea("GLGSV,1,1,01,36,20,200,34,3"));
        look();
        CHECK_EQ(s_sky.satellite_count, 5);
        CHECK(find('J', 1) != nullptr && find('J', 1)->signal_count == 2 && find('S', 123) != nullptr && find('S', 123)->signal_count == 2);
    }

    void test_limits()
    {
        // 64 satellites of one group, 3 signals
        start();
        const auto group = [](const char *talker, int first, int count, const char *signal)
        {
            std::string text;
            const int messages = (count + 3) / 4;
            for (int m = 0; m < messages; ++m)
            {
                std::string body = std::string(talker) + "GSV," + std::to_string(messages) + "," + std::to_string(m + 1) + "," + std::to_string(count);
                for (int i = m * 4; i < std::min(count, m * 4 + 4); ++i)
                    body += "," + std::to_string(first + i) + "," + std::to_string(i % 91) + "," + std::to_string(i * 5 % 360) + "," + std::to_string(20 + i % 30);
                text += nmea(body + "," + signal);
            }
            return text;
        };
        feed(group("GB", 1, 64, "1") + group("GB", 1, 64, "3") + group("GB", 1, 64, "5"));
        look();
        CHECK(s_sky.satellite_count == 64 && s_sky.group_count == 3 && !s_sky.truncated);
        CHECK_EQ(find('C', 64)->signal_count, 3);

        // 120 satellites of four systems, two signals each: 60 sentences; the table keeps 96 and says so
        const std::string crowded = group("GP", 1, 32, "1") + group("GL", 65, 24, "1") + group("GB", 1, 64, "1");
        start();
        for (int i = 0; i < 5; ++i)
        {
            feed(crowded);
            look();
            CHECK(s_sky.satellite_count == GNSS_SKY_SATELLITES && s_sky.truncated && s_sky.group_count == 3);
        }

        // More signals than a satellite has room for
        start();
        for (int s = 1; s <= 8; ++s)
            feed(group("GP", 5, 1, std::to_string(s).c_str()));
        look();
        CHECK(s_sky.group_count == 8 && s_sky.truncated && find('G', 5)->signal_count == GNSS_SKY_SIGNALS);

        // More groups than there is room for
        start();
        for (int s = 1; s <= 30; ++s)
        {
            char signal[4];
            std::snprintf(signal, sizeof(signal), "%X", s);
            feed(group("GP", s, 1, signal));
        }
        look();
        CHECK(s_sky.group_count == GNSS_SKY_GROUPS && s_sky.truncated && s_sky.satellite_count == GNSS_SKY_GROUPS);

        // The longest answer fits, one byte less than it needs does not
        gnss_sky_t worst{};
        worst.state = gnss_sky_state_t::ok;
        worst.age_ms = 10000;
        worst.group_count = GNSS_SKY_GROUPS;
        for (gnss_sky_group_t &g : worst.groups)
            g = {"GP", 2, 255};
        worst.satellite_count = GNSS_SKY_SATELLITES;
        for (gnss_sky_satellite_t &s : worst.satellites)
        {
            s = {'S', 158, -90, 359, gnss_sky_used_t::no, GNSS_SKY_SIGNALS, {}};
            for (gnss_sky_signal_t &signal : s.signals)
                signal = {2, 99}; // L1 P(Y), the longest name
        }
        static char big[32 * 1024];
        CHECK(gnss_sky_json(worst, big, sizeof(big)));
        const size_t length = std::strlen(big);
        const size_t room = gnss_sky_json_size(worst);
        std::printf("longest answer: %u bytes of %u\n", static_cast<unsigned int>(length), static_cast<unsigned int>(room));
        CHECK(length < room && room < length + 1024); // enough, and not much too much
        CHECK(room < 18 * 1024);
        CHECK(gnss_sky_json(worst, big, length + 1));
        CHECK(!gnss_sky_json(worst, big, length));
    }

    void test_used()
    {
        const std::string gsv = nmea("GPGSV,1,1,03,05,50,050,35,07,40,100,30,38,20,200,30,1") + nmea("GLGSV,1,1,02,70,50,050,35,71,40,100,30,1") +
                                nmea("GAGSV,1,1,02,05,50,050,35,07,40,100,30,7");
        const auto used = [](char system, int number)
        { return find(system, number)->used; };
        using enum gnss_sky_used_t;

        // With the system ID (NMEA 4.10): each system says it for its satellites
        start();
        feed(gsv + nmea("GNGSA,A,3,05,38,,,,,,,,,,,1.5,0.9,1.2,1") + nmea("GNGSA,A,3,71,,,,,,,,,,,,1.5,0.9,1.2,2"));
        look();
        CHECK(s_sky.used_reported);
        CHECK(used('G', 5) == yes && used('G', 7) == no && used('S', 125) == yes);
        CHECK(used('R', 6) == no && used('R', 7) == yes);
        CHECK(used('E', 5) == unknown && used('E', 7) == unknown); // no sentence for Galileo
        CHECK(std::strstr(s_text, "\"used_reported\":true") != nullptr);

        // GN without the system ID: 5 could be GPS or Galileo, 70 can only be GLONASS
        start();
        feed(gsv + nmea("GNGSA,A,3,05,70,,,,,,,,,,,1.5,0.9,1.2"));
        look();
        CHECK(used('G', 5) == unknown && used('E', 5) == unknown && used('R', 6) == yes && used('R', 7) == unknown);
        // Only GPS and GLONASS: clear
        start();
        feed(nmea("GPGSV,1,1,02,05,50,050,35,07,40,100,30,1") + nmea("GNGSA,A,3,05,,,,,,,,,,,,1.5,0.9,1.2"));
        look();
        CHECK(used('G', 5) == yes && used('G', 7) == unknown);
        // Talker GP
        start();
        feed(gsv + nmea("GPGSA,A,3,05,,,,,,,,,,,,1.5,0.9,1.2"));
        look();
        CHECK(used('G', 5) == yes && used('G', 7) == no && used('S', 125) == unknown && used('E', 5) == unknown);
        // A full list (12) may be cut: the others are unknown; a second sentence that is not full completes it
        start();
        const std::string full = nmea("GNGSA,A,3,01,02,03,04,06,08,09,10,11,12,13,14,1.5,0.9,1.2,1");
        feed(gsv + full);
        look();
        CHECK(used('G', 5) == unknown && used('G', 7) == unknown);
        feed(full + nmea("GNGSA,A,3,05,,,,,,,,,,,,1.5,0.9,1.2,1"));
        look();
        CHECK(used('G', 5) == yes && used('G', 7) == no);
        // No fix: nothing used. An older set does not count
        start();
        feed(gsv + nmea("GNGSA,A,3,05,07,,,,,,,,,,,1.5,0.9,1.2,1"));
        host_now_us += 1000000;
        feed(gsv + nmea("GNGSA,A,1,,,,,,,,,,,,,99.9,99.9,99.9,1"));
        look();
        CHECK(used('G', 5) == no && used('G', 7) == no);
        // Cut or overlong GSA
        start();
        feed(gsv + nmea("GNGSA,A,3,05") + nmea("GNGSA" + std::string(70, ',')) + nmea("GNGSA"));
        look();
        CHECK(used('G', 5) == unknown);
        // GSA stops
        start();
        feed(gsv + nmea("GPGSA,A,3,05,,,,,,,,,,,,1.5,0.9,1.2"));
        host_now_us += 10001000;
        feed(gsv);
        look();
        CHECK(!s_sky.used_reported && used('G', 5) == unknown);
    }

    // The reader task writes while the sky is put together: always whole groups, never a mix, or no answer
    void test_concurrent_writer()
    {
        start();
        const std::vector<std::string> second = nine_groups();
        // The reader hands over the sentence without the end of the line
        std::vector<std::string> sentences;
        for (const std::string &sentence : second)
            sentences.push_back(sentence.substr(0, sentence.size() - 2));
        sentences.push_back("$GNGSA,A,3,05,11,,,,,,,,,,,1.5,0.9,1.2,1*00");
        // A second of the receiver takes the writer less than 1 ms; the reader looks from 5 s later, so that neither the
        // sentences it writes meanwhile nor a pause of a thread make an age of more than 10 s or less than 0
        std::atomic<uint32_t> second_ms{now_ms()};
        const uint32_t far_ms = now_ms() + 1000000000;
        std::atomic<bool> stop{false};
        std::atomic<uint32_t> written{0};
        std::atomic<int> pause_us{50};
        CHECK(gnss_sky_open(far_ms)); // stays on without further calls
        const auto write_second = [&]
        {
            uint32_t offset_ms = 0;
            for (const std::string &sentence : sentences)
            {
                gnss_sky_note(sentence.c_str(), sentence.compare(3, 3, "GSA") != 0, second_ms.load() + offset_ms);
                offset_ms += 10;
                ++written;
                const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(pause_us.load());
                while (std::chrono::steady_clock::now() < until)
                {
                }
            }
            second_ms += 1000;
        };
        for (int round = 0; round < 8; ++round) // the ring is full
            write_second();
        std::thread writer([&]
                           {
            while (!stop.load())
                write_second(); });
        int answers = 0;
        int none = 0;
        for (int i = 0; i < 6000; ++i)
        {
            pause_us = i < 4000 ? 50 : 0; // 0: the writer goes round the ring during a pass, many tries fail
            if (!gnss_sky_build(second_ms.load() + 4000, &s_sky))
            {
                ++none;
                continue;
            }
            ++answers;
            CHECK_EQ(s_sky.satellite_count, 27);
            CHECK_EQ(s_sky.group_count, 9);
            CHECK(s_sky.used_reported && find('G', 5)->used == gnss_sky_used_t::yes && find('G', 2)->used == gnss_sky_used_t::no);
            CHECK(cn0(find('G', 5), 1) == 39 && cn0(find('G', 5), 8) == 43 && cn0(find('E', 31), 7) == 30);
        }
        stop = true;
        writer.join();
        std::printf("concurrent writer: %d answers, %d without one, %u sentences\n", answers, none, static_cast<unsigned int>(written.load()));
        CHECK(answers > 1000);
        gnss_sky_note("$GPGSV,1,1,00*79", true, far_ms + 20000); // the recording ends
    }

    // The satellite count of gnss_nmea.cpp and the time do not depend on the sky view
    void test_nothing_else_changes()
    {
        static std::vector<int> reported;
        std::vector<int> reference;
        for (const bool open : {false, true})
        {
            start(open);
            reported.clear();
            gnss_nmea_init(gnss_nmea_config_t{nullptr, [](uint8_t count) { reported.push_back(count); }});
            feed(join(nine_groups()));
            nmea_rmc_time_t time{};
            feed(nmea("GNRMC,123519.00,A,4800.00000,N,01100.00000,E,0.0,0.0,281026,,,A,V"));
            CHECK(gnss_nmea_wait_valid_rmc(1, host_now_us, &time));
            CHECK(time.hour == 12 && time.minute == 35 && time.second == 19);
            if (!open)
                reference = reported;
        }
        CHECK(!reference.empty() && reported == reference);
    }

    void write_seeds(const char *directory)
    {
        const std::string streams[] = {
            join(nine_groups()),
            nmea("GPGSV,1,1,02,05,45,120,38,33,30,180,,1") + nmea("GNGSA,A,3,05,33,,,,,,,,,,,1.5,0.9,1.2,1"),
            nmea("GLGSV,1,1,02,70,50,050,35,71,40,100,30,1") + nmea("GAGSV,1,1,01,05,50,050,35,7") + nmea("GNGSA,A,3,71,05,,,,,,,,,,,1.5,0.9,1.2"),
        };
        for (size_t i = 0; i < std::size(streams); ++i)
        {
            FILE *file = std::fopen((std::string(directory) + "/seed_" + std::to_string(i)).c_str(), "wb");
            if (file == nullptr)
                continue;
            std::fwrite(streams[i].data(), 1, streams[i].size(), file);
            std::fclose(file);
        }
    }
}

#ifndef HOST_FUZZ
int main(int argc, char **argv)
{
    if (argc == 3 && std::strcmp(argv[1], "--seeds") == 0)
    {
        write_seeds(argv[2]);
        return 0;
    }
    test_nine_groups();
    test_malformed();
    test_numbering();
    test_limits();
    test_used();
    test_concurrent_writer();
    test_nothing_else_changes();
    test_states(); // last: it lets the 32-bit clock wrap
    std::printf("gnss_sky_test: %d checks, %d failed\n", host_checks, host_failures);
    return host_failures == 0 ? 0 : 1;
}
#else
// Fuzzing: the input is a list of lines, each one handed over as a GSV or GSA sentence whose checksum was right (so that
// the fuzzer need not find checksums). What comes out must be plausible, each satellite once, and its JSON valid.
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    start();
    std::string line;
    for (size_t i = 0; i <= size; ++i)
    {
        if (i < size && data[i] != '\n')
        {
            if (data[i] != '\r' && data[i] != 0)
                line += static_cast<char>(data[i]);
            continue;
        }
        if (line.size() > 5 && line.size() < 128)
            gnss_sky_note(line.c_str(), line.compare(3, 3, "GSA") != 0, now_ms());
        line.clear();
        host_now_us += 37000;
    }
    look();
    CHECK(s_sky.satellite_count <= GNSS_SKY_SATELLITES && s_sky.group_count <= GNSS_SKY_GROUPS);
    for (size_t i = 0; i < s_sky.satellite_count; ++i)
    {
        const gnss_sky_satellite_t &s = s_sky.satellites[i];
        CHECK(std::strchr("GRECJIS", s.system) != nullptr && s.system != '\0' && s.number >= 1 && s.number <= 158);
        CHECK(s.elevation == GNSS_SKY_NO_ELEVATION || (s.elevation >= -90 && s.elevation <= 90));
        CHECK(s.azimuth >= GNSS_SKY_NO_AZIMUTH && s.azimuth < 360);
        CHECK(s.signal_count <= GNSS_SKY_SIGNALS);
        CHECK(find(s.system, s.number) == &s);
    }
    cJSON *root = cJSON_Parse(s_text);
    CHECK(root != nullptr);
    cJSON_Delete(root);
    if (host_failures != 0)
        __builtin_trap();
    return 0;
}
#endif
