// Read-only: lists every render session the mod would see (exe, state, volume, peak). Changes nothing.
// cl /nologo /EHsc sessions.cpp ole32.lib
#include <windows.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <stdio.h>

int main() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* e = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                (void**)&e))) return 1;
    IMMDeviceCollection* list = nullptr;
    e->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &list);
    UINT n = 0;
    list->GetCount(&n);
    int bad = 0;
    for (UINT d = 0; d < n; ++d) {
        IMMDevice* dev = nullptr;
        IAudioSessionManager2* mgr = nullptr;
        IAudioSessionEnumerator* se = nullptr;
        list->Item(d, &dev);
        if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&mgr))) { ++bad; continue; }
        mgr->GetSessionEnumerator(&se);
        int c = 0;
        se->GetCount(&c);
        printf("device %u: %d sessions\n", d, c);
        for (int i = 0; i < c; ++i) {
            IAudioSessionControl* s = nullptr;
            se->GetSession(i, &s);
            IAudioSessionControl2* s2 = nullptr;
            ISimpleAudioVolume* v = nullptr;
            IAudioMeterInformation* m = nullptr;
            HRESULT h1 = s->QueryInterface(__uuidof(IAudioSessionControl2), (void**)&s2);
            HRESULT h2 = s->QueryInterface(__uuidof(ISimpleAudioVolume), (void**)&v);
            HRESULT h3 = s->QueryInterface(__uuidof(IAudioMeterInformation), (void**)&m);
            DWORD pid = 0;
            AudioSessionState st = AudioSessionStateExpired;
            float vol = -1, peak = -1;
            if (s2) s2->GetProcessId(&pid), s2->GetState(&st);
            if (v) v->GetMasterVolume(&vol);
            if (m) m->GetPeakValue(&peak);
            char exe[MAX_PATH] = "?";
            if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                DWORD len = MAX_PATH;
                QueryFullProcessImageNameA(h, 0, exe, &len);
                CloseHandle(h);
            }
            const char* b = strrchr(exe, 0x5C);
            printf("  %-28s pid %6lu sys %d state %d vol %.2f peak %.4f  qi %08lX %08lX %08lX\n", b ? b + 1 : exe,
                   pid, s2 ? s2->IsSystemSoundsSession() == S_OK : -1, st, vol, peak, h1, h2, h3);
            bad += FAILED(h1) || FAILED(h2) || FAILED(h3);
            if (m) m->Release();
            if (v) v->Release();
            if (s2) s2->Release();
            s->Release();
        }
        se->Release();
        mgr->Release();
        dev->Release();
    }
    printf("%s\n", bad ? "FAILED" : "ok");
    return bad != 0;
}
