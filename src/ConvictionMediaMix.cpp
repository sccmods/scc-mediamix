// ConvictionMediaMix - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, Conviction_game.exe:
// retail 1.04 and the Ubisoft Connect 2015 build; the addresses in comments are retail).
//
// The music you play in other programs (a music player, a browser) follows the action: it fades to one
// volume while you sneak, another in combat and another once no enemies are left in the area. While it
// plays, the game's own soundtrack can fade out.
//
// Game state (read only, game thread, chained UGameEngine::Tick; see notes\media-mix.md):
//   * Guards: LevelInfo (0x592735) +0xC64 AI pawns -> +0xA38 controller -> +0x5E8 warrior perception.
//     Alive, active, not friendly = an enemy in the area. Perception mode +0x568 == 2 with an enemy-info
//     stage >= MinStage (4 = REAL_LKP) toward a player = active combat (the reinforcement alarm is not used).
//   * Paused / menus / loading: no player pawn, or LevelInfo +0x688 TimeSeconds frozen.
// Soundtrack: Dare category 8 (music) goes through the audio subsystem's vtable 0xF4A494 slot +0xBC
//   (0x472103: clamp the dB to -96..0, x 0.25, -24 = silent, then 0xB59660(bus +0x188, dB)). The slot is
//   wrapped: every music value the game sets is kept, and the bus gets it scaled by the fade.
// Other programs: Windows audio sessions (IAudioSessionManager2 on every active render device), their
//   ISimpleAudioVolume scaled from the volume each one had, on a worker thread. The volumes in use are
//   kept in scripts\.log\ConvictionMediaMix.restore until they are back, so a crash is undone on the next
//   start; ExitProcess (import 0xF29258) waits for the restore.
//
// Co-op: reads synced state and changes only this PC's sound, so it is safe in co-op.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#define SCC_LOG_LOCK
#include "scc.h"

using scc::g_log;
using scc::g_ini;
using scc::IsGameProcess;
using scc::OpenLog;
using scc::Log;
using scc::ReadFloat;
using scc::CheckBytes;
using scc::PatchSlot;
using scc::Trim;

namespace {

// ---------------------------------------------------------------------------------------------
// Game addresses (Conviction_game.exe, image base 0x400000, no ASLR). Comments give retail 1.04
// addresses; ResolveAddresses picks the running build's (0 = unknown build).
// ---------------------------------------------------------------------------------------------
DWORD VT_GameEngine = 0;
constexpr DWORD SLOT_Tick = 0x5C;              // void __thiscall(engine, float dt), ret 4
DWORD FN_Tick = 0;
DWORD VT_AudioSub = 0;                         // UDareAudioSubsystem
constexpr DWORD SLOT_SetCategoryVolume = 0xBC; // __thiscall(sub, BYTE category, float dB), ret 8
DWORD FN_SetCategoryVolume = 0;
DWORD FN_SetBusVolume = 0;                     // __cdecl(bus, float dB)
constexpr DWORD SUB_MusicBus = 0x188;
constexpr int CAT_Music = 8;
DWORD IAT_ExitProcess = 0;
DWORD FN_GetLevelInfo = 0;                     // ALevelInfo* __cdecl()
DWORD VT_LevelInfo = 0;                        // AEchelonLevelInfo
DWORD VT_WarriorPerception = 0;
DWORD VT_UndercoverPerception = 0;
DWORD g_exeEnd = 0;                            // 0x400000 + SizeOfImage
DWORD SIG_MusicBus = 0, SIG_SetBusCall = 0, SIG_MusicSlider = 0, SIG_AIPawns = 0, SIG_Mode = 0, SIG_Enemies = 0,
      SIG_Stage = 0, SIG_Players = 0;

void ResolveAddresses() {  //                   retail 1.04   Ubisoft 2015
    VT_GameEngine = scc::VA(0x010B7FEC, 0x010B8044);
    FN_Tick = scc::VA(0x0079F0D9, 0x0079F601);
    VT_AudioSub = scc::VA(0x00F4A494, 0x00F4A4D4);
    FN_SetCategoryVolume = scc::VA(0x00472103, 0x004726A9);
    FN_SetBusVolume = scc::VA(0x00B59660, 0x00B59A60);
    IAT_ExitProcess = scc::VA(0x00F29258, 0x00F29254);
    FN_GetLevelInfo = scc::VA(0x00592735, 0x00592CA9);
    VT_LevelInfo = scc::VA(0x01000FB4, 0x01000FEC);
    VT_WarriorPerception = scc::VA(0x0105094C, 0x010509B4);
    VT_UndercoverPerception = scc::VA(0x01050B04, 0x01050B6C);
    g_exeEnd = 0x400000 + scc::GameImageSize(); // the running exe's end, Steam's included
    SIG_MusicBus = scc::VA(0x00472170, 0x00472716);
    SIG_SetBusCall = scc::VA(0x004721A5, 0x0047274B);
    SIG_MusicSlider = scc::VA(0x004D8051, 0x004D8450);
    SIG_AIPawns = scc::VA(0x006385AB, 0x0063876E);  // and the next four at the same distance
    SIG_Mode = scc::VA(0x005F452E, 0x005F46F1);
    SIG_Enemies = scc::VA(0x006B6A00, 0x006B6EA0);
    SIG_Stage = scc::VA(0x006B8FB7, 0x006B9457);
    SIG_Players = scc::VA(0x005915DD, 0x00591AF7);
}

constexpr DWORD LI_TimeSeconds = 0x688;
constexpr DWORD LI_Game = 0x7FC;
constexpr DWORD LI_AIPawns = 0xC64;
constexpr DWORD GI_Players = 0x3C0;
constexpr DWORD PC_Pawn = 0x388;
constexpr DWORD ACTOR_Flags64 = 0x64;          // & 0x100000 player pawn
constexpr DWORD ACTOR_Flags68 = 0x68;          // & 0x4000 is pawn
constexpr DWORD PAWN_Flags6A = 0x6A;           // bit0 perception off
constexpr DWORD PAWN_Flags680 = 0x680;         // 0x20000 bIsFriendly
constexpr DWORD AIPAWN_FlagsA58 = 0xA58;       // 0x40000000 m_bForcedFriendly
constexpr DWORD PAWN_Controller = 0xA38;
constexpr DWORD CTRL_Pawn = 0x5D0;
constexpr DWORD CTRL_Perception = 0x5E8;
constexpr DWORD PER_Active = 0xA8;
constexpr DWORD PER_Enemies = 0xE8;
constexpr DWORD PER_Mode = 0x568;
constexpr DWORD ENEMY_Size = 0x30C;
constexpr DWORD ENEMY_Actor = 0xF8;
constexpr DWORD ENEMY_Stage = 0x159;
constexpr DWORD VSLOT_IsDead = 0x2D0;

struct Sig {
    const DWORD* va;     // + off
    DWORD off;
    const char* hex;     // retail 1.04
    const char* hexUbi;  // Ubisoft 2015 (rel32 / absolute operands differ), null = same as retail
    const char* what;
};
const Sig kSigs[] = {
    {&FN_Tick, 0, "55 8D 6C 24 8C 81 EC 0C 01 00 00 53 56 57 33 FF", nullptr, "UGameEngine::Tick"},
    {&FN_SetCategoryVolume, 0, "55 8B EC F3 0F 10 15 68 9D F4 00 F3 0F 10 45 0C 0F 2F D0 76 05",
     "55 8B EC F3 0F 10 15 B8 9D F4 00 F3 0F 10 45 0C 0F 2F D0 76 05", "SetCategoryVolume"},
    {&SIG_MusicBus, 0, "D9 45 0C 51 D9 1C 24 75 08 FF B1 88 01 00 00", nullptr, "music bus +0x188"},
    {&SIG_SetBusCall, 0, "E8 B6 74 6E 00 59 59 5D C2 08 00", "E8 10 73 6E 00 59 59 5D C2 08 00", "SetBusVolume call"},
    {&SIG_MusicSlider, 0, "6A 08 8B C8 FF 92 BC 00 00 00", nullptr, "music slider -> category 8"},
    {&FN_GetLevelInfo, 0, "E8 29 05 20 00 85 C0 74 0C 8B 10 8B C8 FF 92 04 01 00 00",
     "E8 1E 02 20 00 85 C0 74 0C 8B 10 8B C8 FF 92 04 01 00 00", "GetLevelInfo"},
    {&SIG_AIPawns, 0x00, "8B 8E 68 0C 00 00", nullptr, "LevelInfo+0xC68 AI pawn count"},
    {&SIG_AIPawns, 0x16, "8B 8E 64 0C 00 00", nullptr, "LevelInfo+0xC64 AI pawns"},
    {&SIG_AIPawns, 0x23, "8B 81 38 0A 00 00", nullptr, "pawn+0xA38 controller"},
    {&SIG_AIPawns, 0x2D, "8B 80 E8 05 00 00", nullptr, "controller+0x5E8 perception"},
    {&SIG_AIPawns, 0x37, "F6 80 A8 00 00 00 01", nullptr, "perception+0xA8 bit0 active"},
    {&SIG_Mode, 0, "8B 81 68 05 00 00 C3", nullptr, "perception+0x568 mode"},
    {&SIG_Enemies, 0, "53 56 8B B1 EC 00 00 00 33 C0 85 F6 57 7E 1F 8B B9 E8 00 00 00 8D 97 F8 00 00 00", nullptr,
     "perception enemy infos"},
    {&SIG_Stage, 0, "0F B6 80 59 01 00 00", nullptr, "enemy info +0x159 stage"},
    {&SIG_Players, 0, "8B 81 FC 07 00 00 05 C0 03 00 00 C3", nullptr, "LevelInfo+0x7FC game, +0x3C0 players"},
};

// ---------------------------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------------------------
constexpr int kMaxNames = 96;
struct Config {
    bool enabled = false;
    float stealth = 40.0f, combat = 100.0f, clear = 100.0f, menu = 100.0f;  // % of each program's volume
    float fade = 2.0f;        // s for a full 0..100 swing
    float combatFade = 0.5f;  // s, going into combat
    float combatHold = 4.0f;  // s combat lasts after the last guard loses you
    int minStage = 4;
    bool muteMusic = true;
    float musicFade = 1.5f;
    char apps[kMaxNames][64] = {};
    int nApps = 0;
    char ignore[kMaxNames][64] = {};
    int nIgnore = 0;
    bool log = true;
};
Config g_cfg;
CRITICAL_SECTION g_cfgLock;  // the app lists (worker thread reads them)
char g_dir[MAX_PATH];

float Clamp(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

int ParseNames(const char* s, char (*out)[64]) {
    int n = 0;
    char buf[4096];
    snprintf(buf, sizeof(buf), "%s", s);
    for (char* tok = strtok(buf, ",;"); tok && n < kMaxNames; tok = strtok(nullptr, ",;")) {
        Trim(tok);
        if (!*tok) continue;
        snprintf(out[n], 64, "%s", tok);
        _strlwr(out[n]);
        ++n;
    }
    return n;
}

void LoadConfig() {
    snprintf(g_ini, sizeof(g_ini), "%s\\ConvictionMediaMix.ini", g_dir);
    Config c;
    c.enabled = GetPrivateProfileIntA("MAIN", "Enable", 0, g_ini) != 0;
    c.log = GetPrivateProfileIntA("MAIN", "Log", 1, g_ini) != 0;
    c.stealth = Clamp(ReadFloat("Media", "Stealth", 40.0f), 0.0f, 100.0f);
    c.combat = Clamp(ReadFloat("Media", "Combat", 100.0f), 0.0f, 100.0f);
    c.clear = Clamp(ReadFloat("Media", "Clear", 100.0f), 0.0f, 100.0f);
    c.menu = Clamp(ReadFloat("Media", "Menu", 100.0f), 0.0f, 100.0f);
    c.fade = Clamp(ReadFloat("Media", "Fade", 2.0f), 0.0f, 30.0f);
    c.combatFade = Clamp(ReadFloat("Media", "CombatFade", 0.5f), 0.0f, 30.0f);
    c.combatHold = Clamp(ReadFloat("Media", "CombatHold", 4.0f), 0.0f, 60.0f);
    c.minStage = GetPrivateProfileIntA("Media", "MinStage", 4, g_ini);
    if (c.minStage < 0) c.minStage = 0;
    if (c.minStage > 5) c.minStage = 5;
    char buf[4096];
    GetPrivateProfileStringA("Media", "Apps", "", buf, sizeof(buf), g_ini);
    c.nApps = ParseNames(buf, c.apps);
    GetPrivateProfileStringA("Media", "Ignore", "", buf, sizeof(buf), g_ini);
    c.nIgnore = ParseNames(buf, c.ignore);
    c.muteMusic = GetPrivateProfileIntA("Music", "MuteMusic", 1, g_ini) != 0;
    c.musicFade = Clamp(ReadFloat("Music", "MusicFade", 1.5f), 0.0f, 30.0f);
    EnterCriticalSection(&g_cfgLock);
    g_cfg = c;
    LeaveCriticalSection(&g_cfgLock);
}

void LogSettings(const char* what) {
    Log("%s: Enable=%d Stealth=%.0f Combat=%.0f Clear=%.0f Menu=%.0f Fade=%.1f CombatFade=%.1f CombatHold=%.1f "
        "MinStage=%d MuteMusic=%d MusicFade=%.1f Apps=%d Ignore=%d", what, g_cfg.enabled, g_cfg.stealth,
        g_cfg.combat, g_cfg.clear, g_cfg.menu, g_cfg.fade, g_cfg.combatFade, g_cfg.combatHold, g_cfg.minStage,
        g_cfg.muteMusic, g_cfg.musicFade, g_cfg.nApps, g_cfg.nIgnore);
}

// Whether a program (lower-case exe name) is media this mod may turn down.
bool Included(const char* exe) {
    EnterCriticalSection(&g_cfgLock);
    bool in = g_cfg.nApps == 0;
    for (int i = 0; i < g_cfg.nApps && !in; ++i) in = strcmp(exe, g_cfg.apps[i]) == 0;
    for (int i = 0; i < g_cfg.nIgnore && in; ++i) in = strcmp(exe, g_cfg.ignore[i]) != 0;
    LeaveCriticalSection(&g_cfgLock);
    return in;
}

// ---------------------------------------------------------------------------------------------
// Shared between the game thread and the media worker
// ---------------------------------------------------------------------------------------------
volatile LONG g_targetPct = 10000;  // media volume target, 1/100 %
volatile LONG g_fadeMs = 2000;      // ms for a full swing toward it
volatile LONG g_mediaPlaying = 0;   // worker: some media program is playing
volatile LONG g_musicDown = 0;      // game: soundtrack faded out for media
volatile LONG g_listsChanged = 0;   // game: Apps / Ignore changed
volatile LONG g_quit = 0;
HANDLE g_wake = nullptr, g_done = nullptr;

// ---------------------------------------------------------------------------------------------
// Media worker (own thread, COM MTA)
// ---------------------------------------------------------------------------------------------
const GUID kCtx = {0x5c3d8a41, 0x2f6e, 0x4b7a, {0x9e, 0x13, 0x7d, 0x40, 0x6a, 0xb2, 0x19, 0xc8}};
constexpr float kAudible = 0.0005f;  // session peak (-66 dB) that counts as sound
constexpr double kMinRun = 1.0;      // s of sound before a program counts as playing (not a notification)
constexpr double kGap = 0.6;         // s of silence that ends a run
constexpr double kHold = 3.0;        // s a program still counts as playing after its sound stops
constexpr float kUserMoved = 0.015f; // a volume this far from what we set was changed by the user
constexpr double kEchoBack = 4.0;    // s: stopped while the soundtrack was out, playing again this soon
constexpr int kEchoRuns = 3;         // that many times in a row: it plays the game's own sound back
constexpr int kIdLen = 400;

// What we know about one program's volume (session identifier: stable per program and device).
struct Known {
    wchar_t id[kIdLen];
    float base;     // the program's own volume
    float lastSet;  // what we last set
};
constexpr int kMaxKnown = 128;
Known g_known[kMaxKnown];
int g_nKnown = 0;
bool g_knownDirty = false;

struct Session {
    IAudioSessionControl2* ctl;
    ISimpleAudioVolume* vol;
    IAudioMeterInformation* meter;
    wchar_t inst[kIdLen];  // session instance identifier (one stream owner)
    int known;             // g_known index
    char exe[64];
    float base, lastSet;   // the program's own volume, what we last set
    float mul;             // multiplier behind lastSet
    double runStart, lastSound;
    double stopAt;         // when it last stopped with the soundtrack out, or -1e9
    int echo;              // stop/start cycles in step with the soundtrack
    bool playing, seen;
};
constexpr int kMaxSessions = 64;
Session g_ses[kMaxSessions];
int g_nSes = 0;

double Now() {
    static LARGE_INTEGER f = {};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart);
}

void RestorePath(char* out, size_t n) { snprintf(out, n, "%s\\.log\\ConvictionMediaMix.restore", g_dir); }

// Programs whose volume is not their own right now; the next start puts them back after a crash.
void SaveRestore() {
    char path[MAX_PATH];
    RestorePath(path, sizeof(path));
    int n = 0;
    for (int i = 0; i < g_nKnown; ++i) n += fabsf(g_known[i].lastSet - g_known[i].base) > 0.002f;
    if (!n) {
        DeleteFileA(path);
        return;
    }
    FILE* f = fopen(path, "wb");
    if (!f) return;
    for (int i = 0; i < g_nKnown; ++i) {
        const Known& k = g_known[i];
        if (fabsf(k.lastSet - k.base) <= 0.002f) continue;
        char id[kIdLen * 3];
        if (WideCharToMultiByte(CP_UTF8, 0, k.id, -1, id, sizeof(id), nullptr, nullptr) <= 0) continue;
        fprintf(f, "%.4f\t%.4f\t%s\n", k.base, k.lastSet, id);
    }
    fclose(f);
}

void LoadRestore() {
    char path[MAX_PATH];
    RestorePath(path, sizeof(path));
    FILE* f = fopen(path, "rb");
    if (!f) return;
    char line[kIdLen * 3 + 64];
    while (g_nKnown < kMaxKnown && fgets(line, sizeof(line), f)) {
        char* a = strchr(line, '\t');
        char* b = a ? strchr(a + 1, '\t') : nullptr;
        if (!b) continue;
        Trim(b + 1);
        Known& k = g_known[g_nKnown];
        k.base = Clamp(static_cast<float>(atof(line)), 0.0f, 1.0f);
        k.lastSet = Clamp(static_cast<float>(atof(a + 1)), 0.0f, 1.0f);
        if (MultiByteToWideChar(CP_UTF8, 0, b + 1, -1, k.id, kIdLen) > 0) ++g_nKnown;
    }
    fclose(f);
    if (g_nKnown) Log("%d program volume(s) left turned down last time; restored when they play", g_nKnown);
}

int FindKnown(const wchar_t* id, bool add, float cur) {
    for (int i = 0; i < g_nKnown; ++i)
        if (!wcscmp(g_known[i].id, id)) return i;
    if (!add || g_nKnown >= kMaxKnown) return -1;
    Known& k = g_known[g_nKnown];
    wcsncpy(k.id, id, kIdLen - 1);
    k.id[kIdLen - 1] = 0;
    k.base = k.lastSet = cur;
    return g_nKnown++;
}

void ExeName(DWORD pid, char* out, size_t n) {
    snprintf(out, n, "?");
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return;
    char path[MAX_PATH];
    DWORD len = MAX_PATH;
    if (QueryFullProcessImageNameA(h, 0, path, &len)) {
        const char* s = strrchr(path, '\\');
        snprintf(out, n, "%s", s ? s + 1 : path);
        _strlwr(out);
    }
    CloseHandle(h);
}

void Release(Session& s) {
    if (s.meter) s.meter->Release();
    if (s.vol) s.vol->Release();
    if (s.ctl) s.ctl->Release();
    s.meter = nullptr;
    s.vol = nullptr;
    s.ctl = nullptr;
}

void Remember(Session& s) {
    Known& k = g_known[s.known];
    if (k.base == s.base && k.lastSet == s.lastSet) return;
    k.base = s.base;
    k.lastSet = s.lastSet;
    g_knownDirty = true;
}

// Back to the program's own volume.
void Restore(Session& s) {
    if (!s.vol) return;
    float cur = -1.0f;
    if (SUCCEEDED(s.vol->GetMasterVolume(&cur)) && fabsf(cur - s.lastSet) <= kUserMoved &&
        fabsf(cur - s.base) > 0.002f)
        s.vol->SetMasterVolume(s.base, &kCtx);
    s.lastSet = s.base;
    Remember(s);
}

void Drop(int i) {
    Release(g_ses[i]);
    g_ses[i] = g_ses[--g_nSes];
}

// One session found on a device: track it if it is someone else's media.
void Consider(IAudioSessionControl* c, float mul) {
    IAudioSessionControl2* c2 = nullptr;
    if (FAILED(c->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(&c2))) || !c2) return;
    DWORD pid = 0;
    wchar_t* inst = nullptr;
    wchar_t* id = nullptr;
    bool ok = c2->IsSystemSoundsSession() != S_OK && SUCCEEDED(c2->GetProcessId(&pid)) && pid &&
              pid != GetCurrentProcessId() && SUCCEEDED(c2->GetSessionInstanceIdentifier(&inst)) && inst &&
              SUCCEEDED(c2->GetSessionIdentifier(&id)) && id;
    AudioSessionState st = AudioSessionStateExpired;
    if (ok) ok = SUCCEEDED(c2->GetState(&st)) && st != AudioSessionStateExpired;
    if (ok)
        for (int i = 0; i < g_nSes; ++i)
            if (!wcscmp(g_ses[i].inst, inst)) {
                g_ses[i].seen = true;
                ok = false;
                break;
            }
    char exe[64] = "";
    if (ok) {
        ExeName(pid, exe, sizeof(exe));
        ok = Included(exe) && g_nSes < kMaxSessions;
    }
    ISimpleAudioVolume* vol = nullptr;
    IAudioMeterInformation* meter = nullptr;
    if (ok) ok = SUCCEEDED(c2->QueryInterface(__uuidof(ISimpleAudioVolume), reinterpret_cast<void**>(&vol))) && vol;
    if (ok)
        ok = SUCCEEDED(c2->QueryInterface(__uuidof(IAudioMeterInformation), reinterpret_cast<void**>(&meter))) &&
             meter;
    float cur = 1.0f;
    if (ok) ok = SUCCEEDED(vol->GetMasterVolume(&cur));
    if (ok) {
        Session& s = g_ses[g_nSes];
        memset(&s, 0, sizeof(s));
        s.ctl = c2;
        s.vol = vol;
        s.meter = meter;
        wcsncpy(s.inst, inst, kIdLen - 1);
        snprintf(s.exe, sizeof(s.exe), "%s", exe);
        s.seen = true;
        s.runStart = s.lastSound = s.stopAt = -1e9;
        int k = FindKnown(id, false, cur);
        s.lastSet = cur;
        if (k >= 0 && fabsf(cur - g_known[k].lastSet) <= kUserMoved && fabsf(cur - g_known[k].base) > 0.002f) {
            // Ours from before (the program restarted, or the game crashed): its own volume is the one we kept.
            s.base = g_known[k].base;
            s.mul = s.base > 0.001f ? Clamp(cur / s.base, 0.0f, 1.0f) : mul;
        } else {
            if (k < 0) k = FindKnown(id, true, cur);
            s.base = cur;
            s.mul = 1.0f;
        }
        s.known = k;
        if (k >= 0) {
            ++g_nSes;
            Remember(s);
            Log("Media program %s (pid %lu): volume %.0f%%", exe, pid, s.base * 100.0f);
            c2 = nullptr;
            vol = nullptr;
            meter = nullptr;
        }
    }
    if (meter) meter->Release();
    if (vol) vol->Release();
    if (c2) c2->Release();
    if (inst) CoTaskMemFree(inst);
    if (id) CoTaskMemFree(id);
}

IMMDeviceEnumerator* g_devs = nullptr;

void Enumerate(float mul) {
    for (int i = 0; i < g_nSes; ++i) g_ses[i].seen = false;
    IMMDeviceCollection* list = nullptr;
    if (g_devs && SUCCEEDED(g_devs->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &list)) && list) {
        UINT n = 0;
        list->GetCount(&n);
        for (UINT d = 0; d < n && d < 16; ++d) {
            IMMDevice* dev = nullptr;
            IAudioSessionManager2* mgr = nullptr;
            IAudioSessionEnumerator* se = nullptr;
            if (SUCCEEDED(list->Item(d, &dev)) && dev &&
                SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(&mgr))) && mgr &&
                SUCCEEDED(mgr->GetSessionEnumerator(&se)) && se) {
                int count = 0;
                se->GetCount(&count);
                for (int i = 0; i < count && i < 256; ++i) {
                    IAudioSessionControl* c = nullptr;
                    if (SUCCEEDED(se->GetSession(i, &c)) && c) {
                        Consider(c, mul);
                        c->Release();
                    }
                }
            }
            if (se) se->Release();
            if (mgr) mgr->Release();
            if (dev) dev->Release();
        }
        list->Release();
    }
    for (int i = g_nSes - 1; i >= 0; --i)
        if (!g_ses[i].seen) {
            Log("Media program %s gone", g_ses[i].exe);
            Drop(i);
        }
}

// One pass over a tracked session: keep its volume at base x mul, follow the user's own changes, listen.
bool Step(Session& s, float mul, double now) {
    float cur;
    if (FAILED(s.vol->GetMasterVolume(&cur))) return false;
    if (fabsf(cur - s.lastSet) > kUserMoved) {
        s.base = s.mul >= 0.05f ? Clamp(cur / s.mul, 0.0f, 1.0f) : cur;
        s.lastSet = cur;
        Log("%s: volume set to %.0f%% by the user", s.exe, s.base * 100.0f);
    }
    float want = s.base * mul;
    if (fabsf(want - cur) > 0.002f || (want != cur && (want == 0.0f || want == s.base))) {
        if (FAILED(s.vol->SetMasterVolume(want, &kCtx))) return false;
        s.lastSet = want;
    }
    s.mul = mul;
    Remember(s);

    AudioSessionState st = AudioSessionStateInactive;
    s.ctl->GetState(&st);
    if (st == AudioSessionStateExpired) return false;
    float peak = 0.0f;
    s.meter->GetPeakValue(&peak);
    bool sound;
    if (st != AudioSessionStateActive) sound = false;
    else if (s.lastSet < 0.02f) sound = s.playing;  // too quiet to measure: still playing while the stream runs
    else sound = peak > kAudible * s.lastSet;
    if (sound) {
        if (now - s.lastSound > kGap) s.runStart = now;
        s.lastSound = now;
    }
    bool playing = now - s.lastSound < kHold && s.lastSound - s.runStart >= kMinRun;
    if (playing != s.playing) {
        // A program that falls silent when the soundtrack fades and comes back with it is playing the
        // game's sound back (capture monitoring, mixers): it never counts as media.
        if (!playing) s.stopAt = g_musicDown ? now : -1e9;
        else if (s.echo < kEchoRuns) {
            s.echo = now - s.stopAt < kEchoBack ? s.echo + 1 : 0;
            if (s.echo == kEchoRuns) Log("%s plays the game's own sound back; not counted as media", s.exe);
        }
        if (s.echo < kEchoRuns) Log("%s %s", s.exe, playing ? "playing" : "stopped");
    }
    s.playing = playing;
    return true;
}

DWORD WINAPI MediaThread(LPVOID) {
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    LoadRestore();
    float mul = 1.0f;
    double last = Now(), lastEnum = -1e9, lastSave = 0.0, lastTry = -1e9;
    while (!g_quit) {
        double now = Now();
        float dt = static_cast<float>(Clamp(static_cast<float>(now - last), 0.0f, 0.5f));
        last = now;
        if (!g_devs && now - lastTry > 5.0) {
            lastTry = now;
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                        __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&g_devs))))
                g_devs = nullptr;
            Log("Windows audio sessions: %s", g_devs ? "ok" : "NOT AVAILABLE, media volume left alone");
        }
        float target = Clamp(g_targetPct / 10000.0f, 0.0f, 1.0f);
        float fade = g_fadeMs / 1000.0f;
        float stepMax = fade > 0.0f ? dt / fade : 1.0f;
        mul += Clamp(target - mul, -stepMax, stepMax);
        if (InterlockedExchange(&g_listsChanged, 0))
            for (int i = g_nSes - 1; i >= 0; --i)
                if (!Included(g_ses[i].exe)) {
                    Restore(g_ses[i]);
                    Log("Media program %s no longer included", g_ses[i].exe);
                    Drop(i);
                }
        if (g_devs && now - lastEnum >= 2.0) {
            lastEnum = now;
            Enumerate(mul);
        }
        bool playing = false;
        for (int i = g_nSes - 1; i >= 0; --i) {
            if (!Step(g_ses[i], mul, now)) {
                Log("Media program %s gone", g_ses[i].exe);
                Drop(i);
                continue;
            }
            playing |= g_ses[i].playing && g_ses[i].echo < kEchoRuns;
        }
        InterlockedExchange(&g_mediaPlaying, playing ? 1 : 0);
        if (g_knownDirty && now - lastSave >= 1.0) {
            lastSave = now;
            g_knownDirty = false;
            SaveRestore();
        }
        WaitForSingleObject(g_wake, 50);
    }
    for (int i = 0; i < g_nSes; ++i) {
        Restore(g_ses[i]);
        Release(g_ses[i]);
    }
    g_nSes = 0;
    SaveRestore();
    if (g_devs) g_devs->Release();
    g_devs = nullptr;
    if (SUCCEEDED(co)) CoUninitialize();
    Log("Media volumes restored");
    SetEvent(g_done);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Soundtrack (game thread)
// ---------------------------------------------------------------------------------------------
using SetCatFn = int(__fastcall*)(BYTE* sub, void*, int cat, float db);
using SetBusFn = int(__cdecl*)(DWORD bus, float db);
SetCatFn g_origSetCat = nullptr;  // FN_SetCategoryVolume or another mod's hook (Install)
BYTE* g_sub = nullptr;      // audio subsystem the game set the music on
float g_musicDb = 0.0f;     // the game's own music value (-96..0, before the x0.25)
bool g_musicSeen = false;
float g_musicMul = 1.0f;    // soundtrack fade, 0 = silent
float g_musicApplied = -1.0f;

// The bus dB the game's slot would use for x, then scaled by mul.
float MusicBusDb(float x, float mul) {
    if (x != x) x = 0.0f;
    x = Clamp(x, -96.0f, 0.0f);
    float y = x * 0.25f;
    if (y == -24.0f) return -96.0f;
    if (mul >= 0.9999f) return y;
    if (mul < 0.0005f) return -96.0f;
    return fmaxf(y + 20.0f * log10f(mul), -96.0f);
}

void ApplyMusic() {
    if (!g_musicSeen || !g_sub) return;
    __try {
        if (*reinterpret_cast<DWORD*>(g_sub) != VT_AudioSub) return;
        reinterpret_cast<SetBusFn>(FN_SetBusVolume)(*reinterpret_cast<DWORD*>(g_sub + SUB_MusicBus),
                                                     MusicBusDb(g_musicDb, g_musicMul));
        g_musicApplied = g_musicMul;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

int __fastcall Hook_SetCategoryVolume(BYTE* sub, void* edx, int cat, float db) {
    if (static_cast<BYTE>(cat) != CAT_Music) return g_origSetCat(sub, edx, cat, db);
    if (!g_musicSeen) Log("Game music volume %.1f", db);
    g_sub = sub;
    g_musicDb = db;
    g_musicSeen = true;
    if (g_musicMul >= 0.9999f || *reinterpret_cast<DWORD*>(sub) != VT_AudioSub) {
        g_musicApplied = 1.0f;
        return g_origSetCat(sub, edx, cat, db);
    }
    ApplyMusic();
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Game state (game thread)
// ---------------------------------------------------------------------------------------------
enum State { ST_Menu, ST_Stealth, ST_Combat, ST_Clear };
const char* kStateName[] = {"menu", "stealth", "combat", "clear"};

template <class T>
T& At(BYTE* p, DWORD off) {
    return *reinterpret_cast<T*>(p + off);
}

using IsDeadFn = int(__fastcall*)(BYTE* pawn, void*);
using GetLevelFn = BYTE*(__cdecl*)();

constexpr int kMaxPlayers = 4;

int Players(BYTE* level, BYTE** out) {
    BYTE* game = At<BYTE*>(level, LI_Game);
    if (!game) return 0;
    BYTE** pcs = At<BYTE**>(game, GI_Players);
    int n = At<int>(game, GI_Players + 4);
    int k = 0;
    for (int i = 0; pcs && i < n && i < 8 && k < kMaxPlayers; ++i) {
        BYTE* pawn = pcs[i] ? At<BYTE*>(pcs[i], PC_Pawn) : nullptr;
        if (!pawn || !(At<DWORD>(pawn, ACTOR_Flags64) & 0x100000)) continue;
        out[k++] = pawn;
    }
    return k;
}

// Perception of a living, active, hostile guard, or nullptr.
BYTE* EnemyPerception(BYTE* pawn) {
    if (!pawn || !(At<WORD>(pawn, ACTOR_Flags68) & 0x4000)) return nullptr;
    if (At<DWORD>(pawn, ACTOR_Flags64) & 0x100000) return nullptr;
    BYTE* ctrl = At<BYTE*>(pawn, PAWN_Controller);
    if (!ctrl || At<BYTE*>(ctrl, CTRL_Pawn) != pawn) return nullptr;
    BYTE* per = At<BYTE*>(ctrl, CTRL_Perception);
    if (!per) return nullptr;
    DWORD vt = *reinterpret_cast<DWORD*>(per);
    if (vt != VT_WarriorPerception && vt != VT_UndercoverPerception) return nullptr;
    if (!(At<BYTE>(per, PER_Active) & 1) || (At<BYTE>(pawn, PAWN_Flags6A) & 1)) return nullptr;
    if ((At<DWORD>(pawn, PAWN_Flags680) & 0x20000) || (At<DWORD>(pawn, AIPAWN_FlagsA58) & 0x40000000)) return nullptr;
    auto vtab = *reinterpret_cast<DWORD**>(pawn);
    if (reinterpret_cast<IsDeadFn>(vtab[VSLOT_IsDead / 4])(pawn, nullptr)) return nullptr;
    return per;
}

bool InCombat(BYTE* per, BYTE* const* players, int np) {
    if (At<int>(per, PER_Mode) != 2) return false;
    BYTE* arr = At<BYTE*>(per, PER_Enemies);
    int n = At<int>(per, PER_Enemies + 4);
    if (!arr || n <= 0 || n > 64) return false;
    for (int i = 0; i < n; ++i) {
        BYTE* e = arr + i * ENEMY_Size;
        BYTE* actor = At<BYTE*>(e, ENEMY_Actor);
        for (int p = 0; p < np; ++p)
            if (actor == players[p] && At<BYTE>(e, ENEMY_Stage) >= g_cfg.minStage) return true;
    }
    return false;
}

// Enemies alive in the area, and whether one of them is fighting a player. False outside a level.
bool Scan(int* alive, bool* combat) {
    *alive = 0;
    *combat = false;
    BYTE* level = reinterpret_cast<GetLevelFn>(FN_GetLevelInfo)();
    if (!level || *reinterpret_cast<DWORD*>(level) != VT_LevelInfo) return false;
    BYTE* players[kMaxPlayers];
    int np = Players(level, players);
    if (!np) return false;
    BYTE** pawns = At<BYTE**>(level, LI_AIPawns);
    int count = At<int>(level, LI_AIPawns + 4);
    for (int i = 0; pawns && i < count && i < 1024; ++i) {
        BYTE* per = EnemyPerception(pawns[i]);
        if (!per) continue;
        ++*alive;
        if (!*combat && InCombat(per, players, np)) *combat = true;
    }
    return true;
}

BYTE* g_lastLevel = nullptr;
float g_lastTime = -1.0f;
float g_frozen = 0.0f;       // real s the game clock has not moved
float g_sinceScan = 1e9f;
float g_sinceCombat = 1e9f;  // real s since a guard last fought a player
float g_emptyFor = 0.0f;     // real s with no enemy alive
int g_alive = 0;
bool g_inLevel = false;
State g_state = ST_Menu;
bool g_wasPlaying = false;
constexpr float kScanEvery = 0.2f;
constexpr float kPaused = 0.3f;     // s of frozen game time = paused
constexpr float kClearAfter = 2.0f; // s with no enemy alive = area clear
constexpr float kLevelGrace = 3.0f; // s after a new level before it can be clear (guards spawn)

void Update(float realDt) {
    realDt = Clamp(realDt, 0.0f, 0.25f);
    BYTE* level = nullptr;
    float now = -1.0f;
    __try {
        level = reinterpret_cast<GetLevelFn>(FN_GetLevelInfo)();
        if (level && *reinterpret_cast<DWORD*>(level) == VT_LevelInfo) now = At<float>(level, LI_TimeSeconds);
        else level = nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        level = nullptr;
    }
    if (level != g_lastLevel) {
        g_lastLevel = level;
        g_lastTime = now;
        g_sinceCombat = 1e9f;
        g_emptyFor = -kLevelGrace;
        g_sinceScan = 1e9f;
    }
    if (level && now == g_lastTime) g_frozen += realDt;
    else g_frozen = 0.0f;
    g_lastTime = now;

    g_sinceScan += realDt;
    if (g_sinceScan >= kScanEvery) {
        g_sinceScan = 0.0f;
        int alive = 0;
        bool combat = false;
        bool in = false;
        __try {
            in = level && Scan(&alive, &combat);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            in = false;
        }
        g_inLevel = in;
        g_alive = alive;
        if (combat) g_sinceCombat = 0.0f;
    }
    if (g_alive == 0) g_emptyFor += realDt;
    else g_emptyFor = fminf(g_emptyFor, 0.0f);
    g_sinceCombat += realDt;

    State st;
    if (!g_inLevel || g_frozen > kPaused) st = ST_Menu;
    else if (g_alive && g_sinceCombat < g_cfg.combatHold) st = ST_Combat;
    else if (!g_alive && g_emptyFor >= kClearAfter) st = ST_Clear;
    else st = ST_Stealth;
    if (st != g_state) {
        Log("State %s -> %s (%d enemies)", kStateName[g_state], kStateName[st], g_alive);
        g_state = st;
    }

    float pct = 100.0f, fade = g_cfg.fade;
    if (g_cfg.enabled && scc::GameIsForeground()) {
        switch (st) {
            case ST_Stealth: pct = g_cfg.stealth; break;
            case ST_Combat: pct = g_cfg.combat, fade = g_cfg.combatFade; break;
            case ST_Clear: pct = g_cfg.clear; break;
            default: pct = g_cfg.menu; break;
        }
    }
    InterlockedExchange(&g_targetPct, static_cast<LONG>(pct * 100.0f));
    InterlockedExchange(&g_fadeMs, static_cast<LONG>(fade * 1000.0f));

    bool playing = g_mediaPlaying != 0;
    if (playing != g_wasPlaying) {
        g_wasPlaying = playing;
        Log("Media %s", playing ? "playing" : "stopped");
    }
    float musicTarget = g_cfg.enabled && g_cfg.muteMusic && playing ? 0.0f : 1.0f;
    float step = g_cfg.musicFade > 0.0f ? realDt / g_cfg.musicFade : 1.0f;
    g_musicMul += Clamp(musicTarget - g_musicMul, -step, step);
    InterlockedExchange(&g_musicDown, g_musicMul < 0.05f ? 1 : 0);
    if (fabsf(g_musicMul - g_musicApplied) > 0.004f || (g_musicMul != g_musicApplied && g_musicMul == musicTarget))
        ApplyMusic();
}

using TickFn = void(__fastcall*)(BYTE* eng, void*, float dt);
TickFn g_origTick = nullptr;  // FN_Tick or another mod's hook (Install)

void __fastcall Hook_Tick(BYTE* eng, void* edx, float dt) {
    __try {
        Update(dt);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_origTick(eng, edx, dt);
}

// ---------------------------------------------------------------------------------------------
// Exit: other programs get their volume back before the process goes
// ---------------------------------------------------------------------------------------------
using ExitFn = void(WINAPI*)(UINT);
ExitFn g_exitNext = nullptr;
HANDLE g_thread = nullptr;

void StopWorker() {
    if (!g_thread || InterlockedExchange(&g_quit, 1)) return;
    SetEvent(g_wake);
    WaitForSingleObject(g_done, 2000);
}

void WINAPI Hook_ExitProcess(UINT code) {
    StopWorker();
    g_exitNext(code);
}

// ---------------------------------------------------------------------------------------------
// Install
// ---------------------------------------------------------------------------------------------
bool InExe(DWORD a) { return a >= 0x400000 && a < g_exeEnd; }

bool Install() {
    if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
        Log("Unexpected image base; disabled");
        return false;
    }
    int build = scc::GameBuild();
    Log("Game build: %s", scc::BuildName(build));
    ResolveAddresses();
    if (!FN_Tick) {
        Log("Not available on %s", scc::BuildName(build));
        return false;
    }
    bool ubi = scc::UbiLayout(build);
    bool ok = true;
    for (const Sig& s : kSigs)
        if (!CheckBytes(*s.va + s.off, ubi && s.hexUbi ? s.hexUbi : s.hex)) {
            Log("Signature mismatch at %08lX (%s)", *s.va + s.off, s.what);
            ok = false;
        }
    const DWORD* eng = reinterpret_cast<const DWORD*>(VT_GameEngine);
    DWORD tick = eng[SLOT_Tick / 4];
    if (tick != FN_Tick && InExe(tick)) {
        Log("UGameEngine::Tick slot holds %08lX, expected %08lX", tick, FN_Tick);
        ok = false;
    }
    DWORD setCat = reinterpret_cast<const DWORD*>(VT_AudioSub)[SLOT_SetCategoryVolume / 4];
    if (setCat != FN_SetCategoryVolume && InExe(setCat)) {
        Log("Audio SetCategoryVolume slot holds %08lX, expected %08lX", setCat, FN_SetCategoryVolume);
        ok = false;
    }
    DWORD exitIat = *reinterpret_cast<const DWORD*>(IAT_ExitProcess);
    FARPROC exitReal = GetProcAddress(GetModuleHandleA("kernel32.dll"), "ExitProcess");
    if (!exitIat || (InExe(exitIat) && exitIat != reinterpret_cast<DWORD>(exitReal))) {
        Log("ExitProcess import at %08lX holds %08lX", IAT_ExitProcess, exitIat);
        ok = false;
    }
    if (!ok) return false;

    if (tick != FN_Tick) Log("UGameEngine::Tick already wrapped (%08lX): chaining", tick);
    g_origTick = reinterpret_cast<TickFn>(tick);
    if (!PatchSlot(VT_GameEngine, SLOT_Tick, reinterpret_cast<void*>(&Hook_Tick))) {
        Log("Could not hook the engine tick");
        return false;
    }
    if (setCat != FN_SetCategoryVolume) Log("SetCategoryVolume already wrapped (%08lX): chaining", setCat);
    g_origSetCat = reinterpret_cast<SetCatFn>(setCat);
    if (!PatchSlot(VT_AudioSub, SLOT_SetCategoryVolume, reinterpret_cast<void*>(&Hook_SetCategoryVolume)))
        Log("Could not hook the music volume; the soundtrack is left alone");

    g_wake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    g_done = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    g_thread = g_wake && g_done ? CreateThread(nullptr, 0, MediaThread, nullptr, 0, nullptr) : nullptr;
    if (!g_thread) {
        Log("Could not start the media thread; media volume left alone");
        return true;
    }
    g_exitNext = reinterpret_cast<ExitFn>(exitIat);
    if (!PatchSlot(IAT_ExitProcess, 0, reinterpret_cast<void*>(&Hook_ExitProcess)))
        Log("Could not hook ExitProcess; volumes are restored on the next start instead");
    return true;
}

}  // namespace

// Re-reads the INI (Conviction.Sync, game thread). Log is start-up only.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    if (!g_dir[0]) return 1;
    bool log = g_cfg.log;
    LoadConfig();
    g_cfg.log = log;
    InterlockedExchange(&g_listsChanged, 1);
    LogSettings("Settings reloaded (Conviction.Sync)");
    return 1;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    if (!IsGameProcess()) return TRUE;

    InitializeCriticalSection(&scc::g_logLock);
    InitializeCriticalSection(&g_cfgLock);
    scc::g_pid = GetCurrentProcessId();
    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    LoadConfig();
    if (g_cfg.log) g_log = OpenLog(g_dir, "ConvictionMediaMix");
    LogSettings("ConvictionMediaMix 1 loaded");
    if (!Install()) Log("Unsupported game build; nothing was changed");
    return TRUE;
}
