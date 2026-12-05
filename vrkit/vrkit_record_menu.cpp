// vrkit recorder - the recorder's entries for the vrkit settings menu. Compile this only in mods that use
// vrkit's menu (vrkit_options). Call once before menu::Init, AFTER all other pages so it is the last page:
//     vrkit::record::RegisterMenuPage("Debug", logFolder, beforeQuit, extraRows);   // extraRows(page): the host adds its own rows above "quit" (may be null)
// (logFolder given: a last entry "Open the log folder and quit the game"; beforeQuit = host's last words in the log)
// and put record::StatusText() into the menu's status line ("REC 12 s left", "saved: capture_...").
//
// The page is deliberately short. The recorder exists to give the developer a reproduction, not to make
// videos for the public: no codec / bitrate / size options (config keys exist for the rare case).
//   Record video               -> record::Capture(): the panel closes, N seconds are recorded with the host's
//                                 logging turned up, the host adds its log and dumps to the capture folder and
//                                 reopens the panel (host: Settings.onCapture phase 1 -> menu::core::SetOpen(true)
//                                 on its render thread when its files are written).
//   Video length               -> 30 / 60 / 90 / 120 seconds (RecordCaptureSec, default 30): the only option.
//   Save the last N seconds    -> record::CaptureReplay(): the same for what was just seen (normal logging).
#include "vrkit_record.h"
#include "vrkit_options.h"
#include "vrkit_menu_core.h"
#include <windows.h>
#include <shellapi.h>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace vrkit { namespace record {

namespace {
std::wstring g_quitFolder; void (*g_beforeQuit)() = nullptr;
// People asked for "the log" rarely find it. This shows them the folder and ends the game at once (a mod that is
// misbehaving may not let the game quit normally, and the log must not be overwritten by more play).
void OpenFolderAndQuit() {
    // whatever happens below, the game is gone in 6 seconds
    CloseHandle(CreateThread(nullptr, 0, [](LPVOID) -> DWORD { Sleep(6000); TerminateProcess(GetCurrentProcess(), 0); return 0; }, nullptr, 0, nullptr));
    if (g_beforeQuit) g_beforeQuit();          // host: last log lines, flush
    Shutdown();                                // finish a running recording's files
    ShellExecuteW(nullptr, L"open", g_quitFolder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    Sleep(1500);                               // let the shell take the request before the process is gone
    TerminateProcess(GetCurrentProcess(), 0);
}
}

void RegisterMenuPage(const char* page, const wchar_t* logFolder, void (*beforeQuit)(), void (*extraRows)(const char* page)) {
    auto& o = Options::Get();
    static char repLabel[64];
    static std::string len;                 // the one option: how long a recording is
    { int c = Config().captureSec; c = c >= 105 ? 120 : c >= 75 ? 90 : c >= 45 ? 60 : 30; Config().captureSec = c; len = std::to_string(c); }
    snprintf(repLabel, sizeof repLabel, "Save the last %d seconds", Config().replaySec);
    o.AddAction(page, "Record video", [] { Capture(); menu::core::SetOpen(false); },
                "For problem reports. This panel closes, the headset picture is recorded with detailed\n"
                "logging, then the panel opens again. Send the whole capture_... folder. Also: Ctrl+F12.")
        .visible = [] { return Config().enable && !Capturing(); };
    auto& l = o.AddChoice(page, "RecordCaptureSec", "Video length", &len, {"30", "60", "90", "120"},
                          "How long 'Record video' records. 30 seconds is usually enough; longer files are\n"
                          "bigger to send (about 150 MB per 30 seconds).", [] { Config().captureSec = atoi(len.c_str()); });
    l.choiceLabels = {"30 seconds", "60 seconds", "90 seconds", "120 seconds"};
    o.AddAction(page, "Stop the recording now", [] { Capture(); },
                "Ends the running recording early and saves it.")
        .visible = [] { return Capturing(); };
    o.AddAction(page, repLabel, [] { CaptureReplay(); },
                "You just saw the problem and were not recording: saves what the headset showed until now\n"
                "into a capture_..._replay folder. Also: Ctrl+F11.")
        .visible = [] { return Config().enable && Config().replaySec > 0 && !Capturing(); };
    if (extraRows) extraRows(page);
    if (logFolder && *logFolder) {
        g_quitFolder = logFolder; g_beforeQuit = beforeQuit;
        o.AddAction(page, "Open the log folder and quit the game", [] { OpenFolderAndQuit(); },
                    "Ends the game immediately (no questions) and opens the folder with the mod's log and the\n"
                    "recordings in Windows Explorer, so you can send them. Take the headset off afterwards.");
    }
}

} } // namespace vrkit::record
