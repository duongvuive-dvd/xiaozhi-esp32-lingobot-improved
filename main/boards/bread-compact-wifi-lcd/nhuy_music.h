// ============================================================================
//  Nhu Y music player: plays MP3 files from the SD card (slot on the back of the
//  4.0" display, header J4) through the speaker, and exposes MCP tools so the AI
//  can list / play / stop songs by voice ("LingoBot ơi, phát bài Count on Me").
//
//  Copy .mp3 files to the root of the SD card or to a folder named "music".
//  The file name (without .mp3) is the song title.
// ============================================================================
#pragma once

#include "application.h"
#include "board.h"
#include "mcp_server.h"
#include "codecs/no_audio_codec.h"

#include <esp_log.h>
#include <esp_random.h>
#include <esp_heap_caps.h>
#include <esp_vfs_fat.h>
#include <driver/sdspi_host.h>
#include <driver/spi_common.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <dirent.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_SIMD
#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

// ---- SD card wiring (display header J4: SD_CS / SD_MOSI / SD_MISO / SD_SCK) ----
#define SD_CS_PIN    GPIO_NUM_10
#define SD_MOSI_PIN  GPIO_NUM_11
#define SD_SCK_PIN   GPIO_NUM_9
#define SD_MISO_PIN  GPIO_NUM_8
#ifndef SD_MOUNT
#define SD_MOUNT     "/sdcard"
#endif

// Codec wrapper: while music is playing the audio service must not power the
// speaker down (it does so after 15 s without its own output).
class NhuYCodec : public NoAudioCodecSimplex {
public:
    using NoAudioCodecSimplex::NoAudioCodecSimplex;
    static std::atomic<bool>& keep_output_on() {
        static std::atomic<bool> flag{false};
        return flag;
    }
    virtual void EnableOutput(bool enable) override {
        if (!enable && keep_output_on().load()) {
            return;
        }
        NoAudioCodecSimplex::EnableOutput(enable);
    }
};

class NhuYMusic {
public:
    static NhuYMusic& Get() {
        static NhuYMusic instance;
        return instance;
    }

    bool mounted() const { return mounted_.load(); }
    bool playing() const { return playing_.load(); }
    bool busy() const { return playing_.load() || pending_.load(); }

    std::string title() {
        std::lock_guard<std::mutex> lock(mutex_);
        return title_;
    }

    // Mount the SD card, scan songs, start the player task and register MCP tools.
    void Initialize() {
        Mount();
        if (mounted_.load()) {
            Scan();
        }
        queue_ = xQueueCreate(1, sizeof(int));
        StartTask();
        RegisterTools();
    }

    // Retry mounting/scanning when idle (e.g. if the SD card was inserted after boot).
    bool Rescan() {
        if (playing_.load() || pending_.load()) {
            return Count() > 0;
        }
        if (!mounted_.load()) {
            Mount();
        }
        if (mounted_.load()) {
            Scan();
        }
        return Count() > 0;
    }

    std::vector<std::string> Titles() {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<std::string> out;
        for (auto& s : songs_) out.push_back(s.title);
        return out;
    }

    int Count() {
        std::lock_guard<std::mutex> lock(mutex_);
        return (int)songs_.size();
    }

    // interrupt = true: stop the current conversation right away (screen button).
    // interrupt = false: let Nhu Y finish her sentence first (voice request).
    bool PlayIndex(int index, bool interrupt) {
        if (index < 0 || index >= Count()) return false;
        stop_.store(true);  // stop a song that is already playing
        interrupt_.store(interrupt);
        pending_.store(true);
        xQueueOverwrite(queue_, &index);
        return true;
    }

    // Returns the index of the chosen song, or -1 when there are no songs.
    int PlayRandom(bool interrupt) {
        int n = Count();
        if (n == 0) return -1;
        int i = (int)(esp_random() % (uint32_t)n);
        int prev = last_index_.load();
        if (n > 1 && i == prev) i = (i + 1) % n;
        return PlayIndex(i, interrupt) ? i : -1;
    }

    // Play the next song in alphabetical order; returns chosen index or -1.
    int PlayNext(bool interrupt) {
        int n = Count();
        if (n == 0) return -1;
        int prev = last_index_.load();
        int i = (prev >= 0) ? ((prev + 1) % n) : 0;
        return PlayIndex(i, interrupt) ? i : -1;
    }

    // True when the request does not name a song: "phát 1 bài nhạc tiếng Anh",
    // "play a song", "bài nào cũng được"...
    static bool IsGenericRequest(const std::string& query) {
        static const char* const generic[] = {
            "nhac", "bai", "hat", "baihat", "tieng", "anh", "viet", "english", "vietnamese",
            "song", "songs", "music", "mot", "cho", "toi", "minh", "ban", "phat", "nghe", "mo",
            "bat", "ngau", "nhien", "ky", "nao", "cung", "duoc", "random", "any", "play", "the",
            "di", "nhe", "voi", "hay", "vui", "nhon", "thieu", "nhi", "tre", "em", "be", "kids",
            "kid", "children", "nursery", "rhyme", "rhymes", "some", "one", "please", "khac",
            "another", "something", "gi", "do", "dau", "it", "nua", "them", "ca", "khuc"};
        for (auto& w : QueryWords(query)) {
            bool is_generic = false;
            for (auto g : generic) {
                if (w == g) { is_generic = true; break; }
            }
            if (!is_generic) return false;
        }
        return true;  // empty query or only generic words
    }

    // Best match by title; accents and case are ignored ("bai ca di hoc" = "Bài ca đi học").
    int Find(const std::string& query) {
        std::string q = Normalize(query);
        if (q.empty()) return -1;
        std::lock_guard<std::mutex> lock(mutex_);
        int best = -1, best_score = 0;
        for (int i = 0; i < (int)songs_.size(); i++) {
            const std::string& t = songs_[i].key;
            int score = 0;
            if (t == q) score = 1000;
            else if (t.find(q) != std::string::npos) score = 500 + (int)q.size();
            else if (q.find(t) != std::string::npos) score = 400 + (int)t.size();
            else score = WordScore(QueryWords(query), songs_[i].title);
            if (score > best_score) {
                best_score = score;
                best = i;
            }
        }
        return best;
    }

    void Stop() {
        pending_.store(false);
        paused_.store(false);
        stop_.store(true);
    }

    // Pause keeps the song position; Resume continues from there.
    void Pause() { if (playing_.load()) paused_.store(true); }
    void Resume() { paused_.store(false); }
    bool paused() const { return paused_.load(); }

private:
    struct Song {
        std::string path;
        std::string title;
        std::string key;  // normalized title for matching
    };

    std::atomic<bool> mounted_{false};
    bool spi_bus_ready_ = false;
    std::mutex mutex_;
    std::vector<Song> songs_;
    std::string title_;
    QueueHandle_t queue_ = nullptr;
    std::atomic<bool> playing_{false};
    std::atomic<bool> pending_{false};
    std::atomic<bool> stop_{false};
    std::atomic<bool> interrupt_{false};
    std::atomic<bool> paused_{false};
    std::atomic<int> last_index_{-1};

    /* ---------------- SD card ---------------- */
    void Mount() {
        if (!spi_bus_ready_) {
            spi_bus_config_t bus = {};
            bus.mosi_io_num = SD_MOSI_PIN;
            bus.miso_io_num = SD_MISO_PIN;
            bus.sclk_io_num = SD_SCK_PIN;
            bus.quadwp_io_num = -1;
            bus.quadhd_io_num = -1;
            bus.max_transfer_sz = 16 * 1024;
            esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
            if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
                ESP_LOGE("NhuYMusic", "SD SPI bus init failed: %s", esp_err_to_name(err));
                return;
            }
            spi_bus_ready_ = true;
        }
        static sdspi_device_config_t slot = {};
        slot.host_id = SPI2_HOST;
        slot.gpio_cs = SD_CS_PIN;
        slot.gpio_cd = SDSPI_SLOT_NO_CD;
        slot.gpio_wp = GPIO_NUM_NC;
        slot.gpio_int = GPIO_NUM_NC;

        esp_vfs_fat_sdmmc_mount_config_t mount = {};
        mount.format_if_mount_failed = false;
        mount.max_files = 3;
        mount.allocation_unit_size = 16 * 1024;

        sdmmc_host_t host = SDSPI_HOST_DEFAULT();
        host.slot = SPI2_HOST;
        sdmmc_card_t* card = nullptr;
        esp_err_t err = esp_vfs_fat_sdspi_mount(SD_MOUNT, &host, &slot, &mount, &card);
        if (err != ESP_OK) {
            ESP_LOGW("NhuYMusic", "No SD card (%s)", esp_err_to_name(err));
            return;
        }
        mounted_.store(true);
        ESP_LOGI("NhuYMusic", "SD card mounted");
    }

    static bool IsMp3(const char* name) {
        size_t n = strlen(name);
        if (n < 5 || name[0] == '.') return false;
        const char* e = name + n - 4;
        return (e[0] == '.') && (e[1] == 'm' || e[1] == 'M') && (e[2] == 'p' || e[2] == 'P') &&
               (e[3] == '3');
    }

    void ScanDir(const std::string& dir) {
        DIR* d = opendir(dir.c_str());
        if (d == nullptr) return;
        struct dirent* ent;
        while ((ent = readdir(d)) != nullptr && songs_.size() < 400) {
            if (!IsMp3(ent->d_name)) continue;
            Song s;
            s.path = dir + "/" + ent->d_name;
            s.title = std::string(ent->d_name, strlen(ent->d_name) - 4);
            // "07 Happy Birthday" -> "Happy Birthday" (number prefixes only sort the files)
            size_t k = 0;
            while (k < s.title.size() && s.title[k] >= '0' && s.title[k] <= '9') k++;
            if (k > 0 && k < s.title.size() && (s.title[k] == ' ' || s.title[k] == '.' ||
                                                 s.title[k] == '-' || s.title[k] == '_')) {
                size_t j = k;
                while (j < s.title.size() && (s.title[j] == ' ' || s.title[j] == '.' ||
                                              s.title[j] == '-' || s.title[j] == '_')) j++;
                if (j < s.title.size()) s.title = s.title.substr(j);
            }
            s.key = Normalize(s.title);
            bool dup = false;
            for (const auto& existing : songs_) {
                if (existing.key == s.key && existing.title == s.title) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                songs_.push_back(std::move(s));
            }
        }
        closedir(d);
    }

    void Scan() {
        std::lock_guard<std::mutex> lock(mutex_);
        songs_.clear();
        ScanDir(SD_MOUNT);
        // FATFS is case-insensitive, so scanning /music covers /MUSIC too.
        ScanDir(SD_MOUNT "/music");
        std::sort(songs_.begin(), songs_.end(),
                  [](const Song& a, const Song& b) { return a.key < b.key; });
        ESP_LOGI("NhuYMusic", "%d songs on SD card", (int)songs_.size());
    }

    /* ---------------- text matching ---------------- */
    // Vietnamese / Latin accents -> plain lowercase ASCII letters.
    static char BaseLetter(uint32_t cp) {
        static const char* const latin =  // U+00C0 .. U+01B0
            "aaaaaa?ceeeeiiii?nooooo??uuuuy??aaaaaa?ceeeeiiii?nooooo??uuuuy?yaaaaaaccccccccdd"
            "ddeeeeeeeeeegggggggghh??iiiiiiiii???jjkk?llllll????nnnnnn???oooooo??rrrrrrssssss"
            "sstttt??uuuuuuuuuuuuwwyyyzzzzzz?????????????????????????????????oo?????????????u"
            "u";
        static const char* const viet =  // U+1EA0 .. U+1EF9
            "aaaaaaaaaaaaaaaaaaaaaaaaeeeeeeeeeeeeeeeeiiiioooooooooooooooooooooooouuuuuuuuuuuu"
            "uuyyyyyyyy";
        if (cp < 0x80) {
            char c = (char)cp;
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            return ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) ? c : ' ';
        }
        if (cp == 0x111 || cp == 0x110) return 'd';
        if (cp >= 0xC0 && cp <= 0x1B0) return latin[cp - 0xC0] == '?' ? ' ' : latin[cp - 0xC0];
        if (cp >= 0x1EA0 && cp <= 0x1EF9) return viet[cp - 0x1EA0];
        return ' ';
    }

    static std::string Words(const std::string& s) {
        std::string out;
        const unsigned char* p = (const unsigned char*)s.c_str();
        while (*p) {
            uint32_t cp;
            int len = 1;
            if (*p < 0x80) cp = *p;
            else if ((*p & 0xE0) == 0xC0 && p[1]) { cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F); len = 2; }
            else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) {
                cp = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
                len = 3;
            } else { cp = ' '; len = 1; }
            char c = BaseLetter(cp);
            if (c != ' ' || (!out.empty() && out.back() != ' ')) out += c;
            p += len;
        }
        while (!out.empty() && out.back() == ' ') out.pop_back();
        return out;
    }

    static std::string Normalize(const std::string& s) {
        std::string w = Words(s), out;
        for (char c : w) if (c != ' ') out += c;
        return out;
    }

    static std::vector<std::string> QueryWords(const std::string& s) {
        std::vector<std::string> v;
        std::string w = Words(s), cur;
        for (char c : w) {
            if (c == ' ') { if (cur.size() > 1) v.push_back(cur); cur.clear(); }
            else cur += c;
        }
        if (cur.size() > 1) v.push_back(cur);
        return v;
    }

    // Word-level match that ignores small words ("you", "the", "of"...): at least half of
    // the meaningful query words must be in the title, otherwise it is not this song.
    static int WordScore(const std::vector<std::string>& q, const std::string& title) {
        static const char* const stop[] = {"the", "a", "an", "of", "to", "you", "my", "me", "i",
                                           "is", "on", "in", "and", "it", "we", "your", "for",
                                           "bai", "hat", "nhac", "phat", "cho", "toi", "minh"};
        std::string t = " " + Words(title) + " ";
        int total = 0, hit = 0;
        for (auto& w : q) {
            bool is_stop = false;
            for (auto st : stop) if (w == st) { is_stop = true; break; }
            if (is_stop) continue;
            total++;
            if (t.find(" " + w + " ") != std::string::npos) hit++;
        }
        if (total == 0 || hit * 2 < total) return 0;
        return hit * 10;
    }

    /* ---------------- MCP tools ---------------- */
    void RegisterTools() {
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool("self.music.list",
                    "List the songs stored on this device's SD card (English and Vietnamese "
                    "songs). Call this to know which songs can be played with self.music.play.",
                    PropertyList(), [this](const PropertyList&) -> ReturnValue {
                        if (Count() == 0 && !busy()) {
                            Rescan();
                        }
                        std::string out = "{\"songs\":[";
                        auto titles = Titles();
                        for (size_t i = 0; i < titles.size(); i++) {
                            if (i) out += ",";
                            out += "\"" + JsonEscape(titles[i]) + "\"";
                        }
                        out += "],\"sd_card\":";
                        out += mounted_.load() ? "true}" : "false}";
                        return out;
                    });
        mcp.AddTool("self.music.play",
                    "Play a song from this device's SD card. ALWAYS use this tool first when "
                    "the user asks to play / listen to a song or music (English or Vietnamese). "
                    "`name` is the song title, accents are optional. If the user does not name "
                    "a specific song (e.g. 'phát 1 bài nhạc tiếng Anh', 'play any song'), pass "
                    "name=\"random\" and a random song is played. The song starts right after "
                    "your reply, so reply with ONE short sentence that says the returned title.",
                    PropertyList({Property("name", kPropertyTypeString)}),
                    [this](const PropertyList& p) -> ReturnValue {
                        if (Count() == 0 && !busy()) {
                            Rescan();
                        }
                        std::string name = p["name"].value<std::string>();
                        if (IsGenericRequest(name)) {
                            int r = PlayRandom(false);
                            if (r < 0) {
                                return std::string("{\"ok\":false,\"error\":\"no songs on SD card\"}");
                            }
                            return "{\"ok\":true,\"playing\":\"" + JsonEscape(TitleAt(r)) +
                                   "\",\"say\":\"Mình mở bài " + JsonEscape(TitleAt(r)) +
                                   " cho bạn nghe nhé!\"}";
                        }
                        int i = Find(name);
                        if (i < 0) {
                            // Not on the card: tell the AI which songs exist so it can suggest
                            // some, instead of silently playing a different song.
                            std::string out = "{\"ok\":false,\"error\":\"this song is not on the "
                                              "SD card; tell the user and suggest 3 songs from "
                                              "available\",\"available\":[";
                            auto titles = Titles();
                            for (size_t k = 0; k < titles.size() && k < 12; k++) {
                                if (k) out += ",";
                                out += "\"" + JsonEscape(titles[k]) + "\"";
                            }
                            return out + "]}";
                        }
                        PlayIndex(i, false);
                        return "{\"ok\":true,\"playing\":\"" + JsonEscape(TitleAt(i)) +
                               "\",\"say\":\"Mình mở bài " + JsonEscape(TitleAt(i)) +
                               " cho bạn nghe nhé!\"}";
                    });
        mcp.AddTool("self.music.play_random",
                    "Play a random song from this device's SD card. Use it whenever the user asks "
                    "for music without naming a song.", PropertyList(),
                    [this](const PropertyList&) -> ReturnValue {
                        if (Count() == 0 && !busy()) {
                            Rescan();
                        }
                        int r = PlayRandom(false);
                        if (r < 0) {
                            return std::string("{\"ok\":false,\"error\":\"no songs\"}");
                        }
                        return "{\"ok\":true,\"playing\":\"" + JsonEscape(TitleAt(r)) +
                               "\",\"say\":\"Mình mở bài " + JsonEscape(TitleAt(r)) +
                               " cho bạn nghe nhé!\"}";
                    });
        mcp.AddTool("self.music.stop", "Stop the song that is playing from the SD card.",
                    PropertyList(), [this](const PropertyList&) -> ReturnValue {
                        Stop();
                        return true;
                    });
        mcp.AddTool("self.music.control",
                    "Control SD card music playback: action must be 'pause', 'resume', 'next', or 'stop'.",
                    PropertyList({Property("action", kPropertyTypeString)}),
                    [this](const PropertyList& p) -> ReturnValue {
                        std::string action = Normalize(p["action"].value<std::string>());
                        if (action == "pause") {
                            Pause();
                            return std::string("{\"ok\":true,\"action\":\"paused\"}");
                        }
                        if (action == "resume") {
                            Resume();
                            return std::string("{\"ok\":true,\"action\":\"resumed\"}");
                        }
                        if (action == "next") {
                            int idx = PlayNext(false);
                            if (idx < 0) {
                                return std::string("{\"ok\":false,\"error\":\"no songs\"}");
                            }
                            return "{\"ok\":true,\"playing\":\"" + JsonEscape(TitleAt(idx)) +
                                   "\",\"say\":\"Mình chuyển sang bài " + JsonEscape(TitleAt(idx)) +
                                   " nhé!\"}";
                        }
                        if (action == "stop") {
                            Stop();
                            return std::string("{\"ok\":true,\"action\":\"stopped\"}");
                        }
                        return std::string("{\"ok\":false,\"error\":\"unknown action\"}");
                    });
    }

    std::string TitleAt(int i) {
        std::lock_guard<std::mutex> lock(mutex_);
        return (i >= 0 && i < (int)songs_.size()) ? songs_[i].title : "";
    }

    static std::string JsonEscape(const std::string& s) {
        std::string o;
        for (char c : s) {
            if (c == '"' || c == '\\') { o += '\\'; o += c; }
            else if ((unsigned char)c >= 0x20) o += c;
        }
        return o;
    }

    /* ---------------- player task ---------------- */
    void StartTask() {
        const uint32_t stack = 32 * 1024;  // minimp3 keeps ~16 KB of scratch on the stack
        BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
            [](void* arg) { static_cast<NhuYMusic*>(arg)->TaskLoop(); }, "nhuy_music", stack, this,
            3, nullptr, 1, MALLOC_CAP_SPIRAM);
        if (ok != pdPASS) {
            xTaskCreatePinnedToCore([](void* arg) { static_cast<NhuYMusic*>(arg)->TaskLoop(); },
                                    "nhuy_music", stack, this, 3, nullptr, 1);
        }
    }

    // Wait until the conversation and TTS playback drain, so the song does not collide on I2S TX.
    bool WaitForIdle() {
        auto& app = Application::GetInstance();
        auto& audio = app.GetAudioService();
        bool aborted = false;
        for (int t = 0; t < 300; t++) {  // up to 30 s
            if (!pending_.load()) return false;
            DeviceState s = app.GetDeviceState();
            if (s == kDeviceStateIdle && audio.IsPlaybackIdle()) return true;
            if (s == kDeviceStateSpeaking && interrupt_.load() && !aborted) {
                app.Schedule([]() { Application::GetInstance().AbortSpeaking(kAbortReasonNone); });
                aborted = true;
            } else if (s == kDeviceStateNotifying && interrupt_.load() && (t % 10) == 0) {
                app.StopListening();  // stops notification cleanly without opening mic
            } else if (s == kDeviceStateListening && (t % 10) == 0) {
                app.ToggleChatState();  // closes the audio channel -> idle
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        return false;
    }

    void TaskLoop() {
        int index = 0;
        while (true) {
            if (xQueueReceive(queue_, &index, portMAX_DELAY) != pdTRUE) continue;
            stop_.store(false);
            if (!WaitForIdle()) {
                pending_.store(false);
                continue;
            }
            Song song;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (index < 0 || index >= (int)songs_.size()) { pending_.store(false); continue; }
                song = songs_[index];
                title_ = song.title;
            }
            last_index_.store(index);
            pending_.store(false);
            PlayFile(song.path);
            std::lock_guard<std::mutex> lock(mutex_);
            title_.clear();
        }
    }

    static void* AllocPreferPsram(size_t size) {
        void* p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (p == nullptr) {
            p = heap_caps_malloc(size, MALLOC_CAP_8BIT);
        }
        return p;
    }

    static void SkipId3v2(FILE* f) {
        uint8_t hdr[10];
        if (fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr) &&
            hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3') {
            uint32_t sz = ((uint32_t)(hdr[6] & 0x7F) << 21) |
                          ((uint32_t)(hdr[7] & 0x7F) << 14) |
                          ((uint32_t)(hdr[8] & 0x7F) << 7) |
                          (uint32_t)(hdr[9] & 0x7F);
            long offset = 10L + (long)sz + ((hdr[5] & 0x10) ? 10L : 0L);
            fseek(f, offset, SEEK_SET);
        } else {
            fseek(f, 0, SEEK_SET);
        }
    }

    void PlayFile(const std::string& path) {
        auto codec = Board::GetInstance().GetAudioCodec();
        FILE* f = fopen(path.c_str(), "rb");
        if (f == nullptr || codec == nullptr) {
            ESP_LOGE("NhuYMusic", "Cannot open %s", path.c_str());
            if (f) fclose(f);
            return;
        }
        const int out_rate = codec->output_sample_rate();
        if (out_rate <= 0) {
            ESP_LOGE("NhuYMusic", "Invalid speaker sample rate %d", out_rate);
            fclose(f);
            return;
        }
        const size_t kBuf = 16 * 1024;
        auto* buf = (uint8_t*)AllocPreferPsram(kBuf);
        auto* dec = (mp3dec_t*)AllocPreferPsram(sizeof(mp3dec_t));
        auto* pcm = (int16_t*)AllocPreferPsram(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t));
        if (buf == nullptr || dec == nullptr || pcm == nullptr) {
            ESP_LOGE("NhuYMusic", "Out of memory");
            free(buf); free(dec); free(pcm); fclose(f);
            return;
        }
        SkipId3v2(f);
        mp3dec_init(dec);
        ESP_LOGI("NhuYMusic", "Playing %s", path.c_str());

        auto& app = Application::GetInstance();
        auto& audio = app.GetAudioService();

        NhuYCodec::keep_output_on().store(true);
        playing_.store(true);
        codec->EnableOutput(true);

        std::vector<int16_t> out;
        out.reserve(4096);
        float pos = 0.0f;   // resampler position (relative to current frame, -1 = last sample)
        int16_t last = 0;
        size_t filled = 0;
        bool eof = false;

        while (!stop_.load()) {
            if (paused_.load()) {
                NhuYCodec::keep_output_on().store(false);
                if (app.GetDeviceState() == kDeviceStateIdle && audio.IsPlaybackIdle()) {
                    codec->EnableOutput(false);  // power down speaker while paused
                }
                while (paused_.load() && !stop_.load()) {
                    vTaskDelay(pdMS_TO_TICKS(50));
                }
                if (stop_.load()) break;
                NhuYCodec::keep_output_on().store(true);
                codec->EnableOutput(true);
            }
            if (app.GetDeviceState() != kDeviceStateIdle || !audio.IsPlaybackIdle()) {
                break;  // user started talking or system audio started playing
            }
            if (!eof && filled < kBuf / 2) {
                size_t r = fread(buf + filled, 1, kBuf - filled, f);
                if (r == 0) eof = true;
                filled += r;
            }
            if (filled == 0) break;
            mp3dec_frame_info_t info;
            int samples = mp3dec_decode_frame(dec, buf, (int)filled, pcm, &info);
            if (info.frame_bytes == 0) {
                if (eof) break;
                if (filled < kBuf) {
                    size_t r = fread(buf + filled, 1, kBuf - filled, f);
                    if (r == 0) eof = true;
                    filled += r;
                    continue;
                }
                // Full buffer with no valid frame sync: discard leading bytes, keep 2 KB tail
                const size_t keep = 2048;
                memmove(buf, buf + (kBuf - keep), keep);
                filled = keep;
                continue;
            }
            filled -= info.frame_bytes;
            memmove(buf, buf + info.frame_bytes, filled);
            if (samples <= 0 || info.hz <= 0) continue;

            // Stereo -> mono
            if (info.channels == 2) {
                for (int i = 0; i < samples; i++) {
                    pcm[i] = (int16_t)(((int)pcm[2 * i] + (int)pcm[2 * i + 1]) / 2);
                }
            }
            // Linear resampling to the speaker rate
            const float step = (float)info.hz / (float)out_rate;
            if (pos < -1.0f) pos = 0.0f;
            out.clear();
            while (pos < (float)(samples - 1)) {
                int i = (int)floorf(pos);
                float fr = pos - (float)i;
                int a = (i < 0) ? last : pcm[i];
                int b = pcm[i + 1];
                out.push_back((int16_t)(a + (b - a) * fr));
                pos += step;
            }
            pos -= (float)samples;
            last = pcm[samples - 1];
            if (!out.empty()) {
                codec->OutputData(out);
            }
        }

        playing_.store(false);
        paused_.store(false);
        NhuYCodec::keep_output_on().store(false);
        if (app.GetDeviceState() == kDeviceStateIdle && audio.IsPlaybackIdle()) {
            codec->EnableOutput(false);
        }
        free(buf);
        free(dec);
        free(pcm);
        fclose(f);
        ESP_LOGI("NhuYMusic", "Stopped");
    }
};
