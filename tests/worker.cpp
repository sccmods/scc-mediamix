// Media worker test on a child process of its own (a -60 dB tone): no other program is touched.
// Checks: the child is found and counts as playing, ducking to 40 %, the user's own volume change,
// restore on a clean stop, restore after a crash (restore file).
// x86 prompt: cl /nologo /EHsc /I..\..\..\common worker.cpp ole32.lib winmm.lib user32.lib, run worker.exe
#include "../src/ConvictionMediaMix.cpp"
#include <mmsystem.h>

static int Tone(int seconds) {
    const DWORD rate = 44100, n = rate * seconds;
    short* pcm = static_cast<short*>(malloc(n * 2));
    for (DWORD i = 0; i < n; ++i) pcm[i] = static_cast<short>(33.0 * sin(6.2831853 * 440.0 * i / rate));
    WAVEFORMATEX f = {WAVE_FORMAT_PCM, 1, rate, rate * 2, 2, 16, 0};
    HWAVEOUT w;
    if (waveOutOpen(&w, WAVE_MAPPER, &f, 0, 0, 0)) return 1;
    WAVEHDR h = {reinterpret_cast<LPSTR>(pcm), n * 2};
    waveOutPrepareHeader(w, &h, sizeof(h));
    waveOutWrite(w, &h, sizeof(h));
    Sleep(seconds * 1000 + 200);
    return 0;
}

static int g_fail = 0;
static void Expect(bool ok, const char* what) {
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    g_fail += !ok;
}

static float ChildVolume() { return g_nSes ? g_ses[0].lastSet : -1.0f; }

static float ActualVolume() {
    float v = -1.0f;
    if (g_nSes && g_ses[0].vol) g_ses[0].vol->GetMasterVolume(&v);
    return v;
}

static void Start() {
    g_quit = 0;
    ResetEvent(g_done);
    g_thread = CreateThread(nullptr, 0, MediaThread, nullptr, 0, nullptr);
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "tone")) return Tone(atoi(argv[2]));
    InitializeCriticalSection(&scc::g_logLock);
    InitializeCriticalSection(&g_cfgLock);
    GetCurrentDirectoryA(MAX_PATH, g_dir);
    char logDir[MAX_PATH];
    snprintf(logDir, sizeof(logDir), "%s\\.log", g_dir);
    CreateDirectoryA(logDir, nullptr);
    char restore[MAX_PATH];
    RestorePath(restore, sizeof(restore));
    DeleteFileA(restore);
    g_log = stdout;
    g_cfg.nApps = 1;
    snprintf(g_cfg.apps[0], 64, "worker.exe");
    g_wake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    g_done = CreateEventA(nullptr, TRUE, FALSE, nullptr);

    char self[MAX_PATH], cmd[MAX_PATH + 16];
    GetModuleFileNameA(nullptr, self, MAX_PATH);
    snprintf(cmd, sizeof(cmd), "\"%s\" tone 20", self);
    STARTUPINFOA si = {sizeof(si)};
    PROCESS_INFORMATION pi;
    if (!CreateProcessA(nullptr, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return 2;

    g_targetPct = 10000;
    g_fadeMs = 400;
    Start();
    Sleep(3500);
    Expect(g_nSes == 1, "child session found");
    Expect(g_mediaPlaying == 1, "child counts as playing");

    g_targetPct = 4000;
    Sleep(1500);
    Expect(fabsf(ActualVolume() - 0.4f) < 0.01f, "ducked to 40%");
    Expect(g_mediaPlaying == 1, "still playing while ducked");

    g_ses[0].vol->SetMasterVolume(0.2f, nullptr);  // the user turns it down in the mixer
    Sleep(300);
    Expect(fabsf(g_ses[0].base - 0.5f) < 0.02f, "user change becomes the program's own volume (50%)");

    InterlockedExchange(&g_quit, 1);
    SetEvent(g_wake);
    WaitForSingleObject(g_done, 3000);
    IMMDeviceEnumerator* e = nullptr;  // the worker released its sessions; look again from here
    float after = -1.0f;
    {
        g_quit = 0;
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                         reinterpret_cast<void**>(&g_devs));
        Enumerate(1.0f);
        after = ActualVolume();
        (void)co;
        (void)e;
    }
    Expect(fabsf(after - 0.5f) < 0.01f, "clean stop restores 50%");
    Expect(GetFileAttributesA(restore) == INVALID_FILE_ATTRIBUTES, "no restore file after a clean stop");

    // Crash: duck, let it save, kill the worker thread.
    for (int i = g_nSes - 1; i >= 0; --i) Drop(i);
    g_devs->Release();
    g_devs = nullptr;
    g_nKnown = 0;
    g_targetPct = 4000;
    Start();
    Sleep(3500);
    TerminateThread(g_thread, 0);
    g_devs = nullptr;
    g_nSes = 0;
    g_nKnown = 0;
    Expect(GetFileAttributesA(restore) != INVALID_FILE_ATTRIBUTES, "restore file while ducked");
    g_targetPct = 10000;
    g_fadeMs = 0;
    Start();
    Sleep(3000);
    Expect(fabsf(ActualVolume() - 0.5f) < 0.01f, "next start puts the crashed volume back (50%)");
    Expect(GetFileAttributesA(restore) == INVALID_FILE_ATTRIBUTES, "restore file gone");

    InterlockedExchange(&g_quit, 1);
    SetEvent(g_wake);
    WaitForSingleObject(g_done, 3000);
    TerminateProcess(pi.hProcess, 0);
    printf("%s\n", g_fail ? "FAILED" : "all ok");
    return g_fail;
}
