// "TacticBunnies Launcher.exe": starts the game, updates and compiles the build, compiles the shaders and downloads the
// upscaler DLLs. SDL3 for the window and the controller, Dear ImGui's draw lists for the picture. Built by
// tools/dev_build.py into build/mrkb/; the build jobs need the project folder two levels up, the rest only the game.
//
// Everything is reached with up/down (left/right in a question), A/Enter, B/Esc; the right stick scrolls the log.
// KB_LAUNCHER_TEST="DOWN,A,WAIT60,DONE,SHOT=x.bmp,QUIT" presses keys by itself, one every ten frames (docs/building.md).
#include <SDL3/SDL.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <deque>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "imgui.h"
#include "../runtime/window_sizes.h"
extern "C" {
#include "../runtime/cfg.h"
}

// The shared configuration code reports diagnostics through the host it runs in.
extern "C" void rt_log(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    SDL_LogMessageV(SDL_LOG_CATEGORY_APPLICATION, SDL_LOG_PRIORITY_DEBUG, fmt, args);
    va_end(args);
}

extern "C" [[noreturn]] void rt_fatal(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    SDL_LogMessageV(SDL_LOG_CATEGORY_APPLICATION, SDL_LOG_PRIORITY_CRITICAL, fmt, args);
    va_end(args);
    abort();
}

namespace fs = std::filesystem;

static const unsigned char roboto[] = {
#embed "../runtime/ui/fonts/Roboto-Medium.ttf"
};

static constexpr float W = 1280, H = 720;   // the layout's own units; scaled to the window
static constexpr ImU32 NAVY = IM_COL32(16, 30, 74, 255), WHITE = IM_COL32(255, 255, 255, 255),
                       YELLOW = IM_COL32(255, 205, 40, 255), RED = IM_COL32(200, 30, 45, 255),
                       GREY = IM_COL32(74, 86, 122, 255), PAPER = IM_COL32(255, 252, 240, 255);

static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *font_tex;
static ImFont *f_title, *f_head, *f_body;
static float S = 1, OX, OY;                 // layout units to pixels
static float made_for;                      // the scale the fonts were made for
static ImDrawList *dl;
static fs::path dir, root;                  // the game's folder; the project folder, empty without one
static bool quit;

// ---- jobs: one program at a time, its output in lines

static struct {
    std::mutex m;
    std::deque<std::string> lines;
    std::string title, phase;
    int done = 0, total = 0;
    std::thread reader;
    HANDLE group = nullptr;                 // a job object: Stop and closing the launcher end every child
    std::atomic<bool> running = false;
    bool stopped = false;
    DWORD code = 0;
    Uint64 t0 = 0, t1 = 0;
} J;

// "[12/300]", "emitted 12/300" and "12 of 300"; false without a count.
static bool parse_progress(const char *s, int *a, int *b) {
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9' || (p > s && p[-1] >= '0' && p[-1] <= '9')) continue;
        if ((sscanf(p, "%d/%d", a, b) == 2 || sscanf(p, "%d of %d", a, b) == 2) && *b > 0 && *a <= *b) return true;
    }
    return false;
}

static void job_line(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == ' ')) s.pop_back();
    if (s.empty()) return;
    if (s.rfind("[host] ", 0) == 0) s.erase(0, 7);
    int a, b;
    std::lock_guard l(J.m);
    if (parse_progress(s.c_str(), &a, &b)) J.done = a, J.total = b;
    if (s.rfind("gfx_shader: prewarm: ", 0) == 0) J.phase = "Translating shaders";
    else if (s.rfind("vk_pipeline: library prebuild: ", 0) == 0) J.phase = "Building them in the graphics driver";
    else if (s.rfind("vk: using gpu ", 0) == 0) J.title += " for" + s.substr(s.find(':', 4) + 1);
    else if (s.rfind("== ", 0) == 0) J.phase = s.substr(3), J.done = J.total = 0;   // a step of tools/dev_build.py
    J.lines.push_back(std::move(s));
    if (J.lines.size() > 2000) J.lines.pop_front();
}

static bool start(std::wstring cmd, const fs::path &cwd, HANDLE out, HANDLE group, PROCESS_INFORMATION *pi) {
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    if (out) si.dwFlags = STARTF_USESTDHANDLES, si.hStdOutput = si.hStdError = out;
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, out != nullptr, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                        cwd.c_str(), &si, pi)) return false;
    if (group) AssignProcessToJobObject(group, pi->hProcess);
    ResumeThread(pi->hThread);
    CloseHandle(pi->hThread);
    return true;
}

static void job_start(const char *title, const std::wstring &cmd, const fs::path &cwd) {
    if (J.reader.joinable()) J.reader.join();
    if (J.group) CloseHandle(J.group);
    J.group = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(J.group, JobObjectExtendedLimitInformation, &li, sizeof li);
    J.lines.clear(), J.title = title, J.phase = "Starting", J.done = J.total = 0, J.stopped = false, J.code = 1;
    J.t0 = SDL_GetTicks(), J.running = true;
    J.reader = std::thread([cmd, cwd] {
        SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
        HANDLE r = nullptr, w = nullptr;
        PROCESS_INFORMATION pi = {};
        if (CreatePipe(&r, &w, &sa, 0)) {
            SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
            const bool ok = start(cmd, cwd, w, J.group, &pi);
            const DWORD err = GetLastError();
            CloseHandle(w);
            if (!ok) job_line("Could not start the program (Windows error " + std::to_string(err) + ")");
            char buf[4096];
            std::string line;
            for (DWORD n; ok && ReadFile(r, buf, sizeof buf, &n, nullptr) && n;)
                for (DWORD i = 0; i < n; i++)
                    if (buf[i] == '\n') job_line(line), line.clear();
                    else line += buf[i];
            job_line(line);
            CloseHandle(r);
            if (ok) {
                WaitForSingleObject(pi.hProcess, INFINITE);
                GetExitCodeProcess(pi.hProcess, &J.code);
                CloseHandle(pi.hProcess);
            }
        }
        J.t1 = SDL_GetTicks();
        J.running = false;
    });
}

static std::wstring quoted(const fs::path &p) { return L"\"" + p.wstring() + L"\""; }
static std::wstring python(const std::wstring &args) { return quoted(root / "toolchain/python/python.exe") + L" -u " + args; }

// ---- what is there

static std::atomic<ShaderCacheStatus> cache_status{CACHE_PRIMARY};
static bool has_game;
static int newer;                           // source files newer than what was built from them
static std::string built;

static void look() {
    std::error_code ec;
    const fs::path exe = dir / "tacticbunnies.exe";
    has_game = fs::exists(exe, ec);
    newer = 0, built.clear();
    if (!has_game) return;
    const auto t = fs::last_write_time(exe, ec);
    const time_t tt = std::chrono::system_clock::to_time_t(
        std::chrono::time_point_cast<std::chrono::system_clock::duration>(fs::file_time_type::clock::to_sys(t)));
    char b[64];
    strftime(b, sizeof b, "%d %b %Y, %H:%M", localtime(&tt));
    built = b;
    if (root.empty()) return;
    for (const char *d : {"runtime", "launcher"})
        for (fs::recursive_directory_iterator it(root / d, ec), end; !ec && it != end; it.increment(ec)) {
            const auto x = it->path().extension();
            if ((x == ".c" || x == ".cpp" || x == ".h" || x == ".inc") && fs::last_write_time(it->path(), ec) > t) newer++;
        }
}

static void check_folder(fs::path cache) {
    auto name = cache.u8string();
    char path[1024] = {};
    if (name.size() < sizeof path) memcpy(path, name.data(), name.size());
    cache_status = cfg_shader_cache(path, sizeof path);
}

// ---- drawing

static ImVec2 P(float x, float y) { return {OX + x * S, OY + y * S}; }
static void box(float x, float y, float w, float h, ImU32 c, float r = 14) { dl->AddRectFilled(P(x, y), P(x + w, y + h), c, r * S); }
static void frame(float x, float y, float w, float h, ImU32 c, float t, float r = 14) {
    dl->AddRect(P(x, y), P(x + w, y + h), c, r * S, 0, t * S);
}
static void text(ImFont *f, float x, float y, ImU32 c, const std::string &s, float wrap = 0) {
    dl->AddText(f, f->FontSize, P(x, y), c, s.data(), s.data() + s.size(), wrap * S);
}
static float width(ImFont *f, const std::string &s) { return f->CalcTextSizeA(f->FontSize, FLT_MAX, 0, s.c_str()).x / S; }

static void fonts() {
    if (made_for == S) return;
    made_for = S;
    ImFontAtlas *a = ImGui::GetIO().Fonts;
    a->Clear();
    wchar_t wd[MAX_PATH];
    GetWindowsDirectoryW(wd, MAX_PATH);
    auto load = [&](const char *name, float size) {
        const std::string p = (fs::path(wd) / "Fonts" / name).string();
        std::error_code ec;
        if (fs::exists(p, ec))
            if (ImFont *f = a->AddFontFromFileTTF(p.c_str(), size * S)) return f;
        ImFontConfig c;
        c.FontDataOwnedByAtlas = false;
        return a->AddFontFromMemoryTTF((void *)roboto, sizeof roboto, size * S, &c);
    };
    f_title = load("seguibl.ttf", 58), f_head = load("seguibl.ttf", 29), f_body = load("seguisb.ttf", 24);
    unsigned char *px;
    int w, h;
    a->GetTexDataAsRGBA32(&px, &w, &h);
    SDL_DestroyTexture(font_tex);
    font_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, w, h);
    SDL_UpdateTexture(font_tex, nullptr, px, w * 4);
    SDL_SetTextureBlendMode(font_tex, SDL_BLENDMODE_BLEND);
    a->SetTexID((ImTextureID)font_tex);
}

static void render(ImDrawData *d) {
    static std::vector<SDL_FColor> col;
    for (ImDrawList *l : d->CmdLists)
        for (const ImDrawCmd &c : l->CmdBuffer) {
            const SDL_Rect r = {(int)c.ClipRect.x, (int)c.ClipRect.y, (int)(c.ClipRect.z - c.ClipRect.x), (int)(c.ClipRect.w - c.ClipRect.y)};
            SDL_SetRenderClipRect(ren, &r);
            const ImDrawVert *v = l->VtxBuffer.Data + c.VtxOffset;
            const int n = l->VtxBuffer.Size - (int)c.VtxOffset;
            col.resize((size_t)n);
            for (int i = 0; i < n; i++) {
                const ImVec4 q = ImGui::ColorConvertU32ToFloat4(v[i].col);
                col[(size_t)i] = {q.x, q.y, q.z, q.w};
            }
            SDL_RenderGeometryRaw(ren, (SDL_Texture *)c.GetTexID(), &v->pos.x, sizeof *v, col.data(), sizeof col[0], &v->uv.x,
                                  sizeof *v, n, l->IdxBuffer.Data + c.IdxOffset, (int)c.ElemCount, sizeof(ImDrawIdx));
        }
    SDL_SetRenderClipRect(ren, nullptr);
}

static void background(float ww, float wh) {
    const ImU32 hi = IM_COL32(40, 140, 225, 255), lo = IM_COL32(190, 238, 255, 255);
    dl->AddRectFilledMultiColor({0, 0}, {ww, wh}, hi, hi, lo, lo);
    const ImVec2 c = P(1010, 640);
    for (int i = 0; i < 24; i += 2) {       // sun rays
        const float a = (float)i * SDL_PI_F / 12, b = (float)(i + 1) * SDL_PI_F / 12, r = ww + wh;
        dl->AddTriangleFilled(c, {c.x + r * cosf(a), c.y + r * sinf(a)}, {c.x + r * cosf(b), c.y + r * sinf(b)}, IM_COL32(255, 255, 255, 26));
    }
    dl->AddCircleFilled(P(1080, 1010), 420 * S, IM_COL32(60, 178, 74, 255), 96);
    dl->AddCircleFilled(P(150, 1130), 520 * S, IM_COL32(38, 150, 66, 255), 96);
    dl->AddRectFilled({0, OY + 690 * S}, {ww, wh}, IM_COL32(38, 150, 66, 255));
}

// ---- screens

struct Item { std::string label; std::function<void()> act; };
enum Screen { HOME, FILES, JOB, SETTINGS, SCREEN_COUNT };
static Screen screen = HOME;
static int focus[SCREEN_COUNT];
static float log_scroll;                    // lines up from the end

static struct {                             // a question; keeps the input until it is answered
    bool open = false;
    std::string title, body;
    std::vector<Item> items;
    int focus = 0;
} Q;

static void ask(const char *title, std::string body, std::vector<Item> items) {
    Q.open = true, Q.title = title, Q.body = std::move(body), Q.items = std::move(items), Q.focus = 0;
}
static void close_question() { Q.open = false; }

static void run(const char *title, const std::wstring &cmd, const fs::path &cwd) {
    close_question();
    job_start(title, cmd, cwd);
    screen = JOB, log_scroll = 0;
}
static void stop_job() {
    J.stopped = J.running;
    TerminateJobObject(J.group, 1);
    close_question();
}
static void ask_quit() {
    if (!J.running) { quit = true; return; }
    ask("Stop and quit?", "Work is still running. What is finished so far is kept.",
        {{"Keep going", close_question}, {"Stop and quit", [] { stop_job(), quit = true; }}});
}
static void no_game() {
    ask("No game here yet", "tacticbunnies.exe is not next to this launcher. Choose \"Compile build\" to make it.", {{"OK", close_question}});
}
static void start_game(const wchar_t *arg) {
    PROCESS_INFORMATION pi;
    if (!has_game) return no_game();
    if (!start(quoted(dir / "tacticbunnies.exe") + arg, dir, nullptr, nullptr, &pi))
        return ask("The game did not start", "Windows error " + std::to_string(GetLastError()) + ".", {{"OK", close_question}});
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hProcess);
    quit = true;
}
static bool no_project() {
    if (!root.empty()) return false;
    ask("The project folder is not here", "This needs the project folder with its tools and toolchain, two levels above this "
        "launcher. This copy can only play, change settings and compile shaders.", {{"OK", close_question}});
    return true;
}

static const struct Vendor { const char *id, *name, *note, *licence, *url, *size; std::vector<const char *> files; } vendors[] = {
    {"nvidia", "NVIDIA DLSS", "Upscaling on GeForce RTX, and frame generation on RTX 40 and newer.", "NVIDIA RTX SDKs License",
     "https://github.com/NVIDIA/DLSS/blob/9981c6350dc58c0ce21f024fd65e31e851c31689/LICENSE.txt", "63 MB",
     {"nvngx_dlss.dll", "nvngx_dlssg.dll"}},
    {"intel", "Intel XeSS", "Upscaling, best on Intel Arc. It runs on other graphics cards too.", "Intel Simplified Software License",
     "https://github.com/intel/xess/blob/8fe81bdbbaf00b3c1b733fd0d830c333dc84e6f0/LICENSE.txt", "74 MB", {"libxess.dll"}},
    {"amd", "AMD FSR 4", "Only for Radeon RX 6000 and newer. FSR 3 and its frame generation are built into the game and need no file.",
     "AMD FidelityFX SDK License",
     "https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX/docs/license.md",
     "35 MB", {"amd_fidelityfx_loader_vk.dll", "amd_fidelityfx_upscaler_vk.dll"}},
};
static bool there(const Vendor &v) {
    std::error_code ec;
    return std::all_of(v.files.begin(), v.files.end(), [&](const char *f) { return fs::exists(dir / f, ec); });
}
static void ask_vendor(const Vendor &v) {
    if (no_project()) return;
    ask(v.name, std::string("This downloads ") + v.size + " from the maker's own GitHub page and checks the files; a file that is "
        "already right is kept. They are used under the " + v.licence + ". By downloading you accept it.",
        {{"Accept and download", [&v] {
              run(v.name, python(L"tools/upscaler_files.py " + std::wstring(v.id, v.id + strlen(v.id)) + L" " + quoted(dir)), root);
          }},
         {"Read the licence", [&v] { SDL_OpenURL(v.url); }},
         {"Cancel", close_question}});
}

struct Setting {
    const char *name, *key;
    const char *choices = nullptr; // use the game's metadata unless the row needs display presets
};
struct SettingsGroup { const char *name; std::vector<Setting> rows; };
static const SettingsGroup groups[] = {
    {"Display", {
        {"Fullscreen", "AC_FULLSCREEN"},
        {"Window size", "AC_WINDOW_SIZE"},
        {"Frame rate", "AC_FPS"}, {"Above 60 FPS", "AC_FPS_UNLOCK"},
        {"Presentation", "AC_VK_PRESENT"}, {"Performance overlay", "AC_PERF_OVERLAY"},
    }},
    {"Picture", {
        {"Internal resolution", "AC_OUTPUT_RES", "auto|1920x1080|2560x1440|3200x1800|3840x2160"},
        {"Picture shape", "AC_ASPECT"},
        {"HUD area", "AC_HUD_AREA"},
    }},
    {"Graphics", {
        {"Ambient occlusion", "AC_AO"}, {"Ray tracing", "AC_RT"}, {"HDR output", "AC_HDR"},
        {"Anisotropic filtering", "AC_ANISO"}, {"Shadow resolution scale", "AC_SHADOW_SCALE", "1|2|3|4"},
        {"Anti-aliasing", "AC_ANTI_ALIASING"}, {"Low latency", "AC_LOW_LATENCY"},
    }},
    {"Upscaling", {
        {"Upscaling", "AC_UPSCALING", "off|auto|dlss|xess|fsr3"}, {"Quality", "AC_UPSCALING_QUALITY"},
        {"Frame generation", "AC_FRAME_GENERATION"}, {"Generation method", "AC_FRAME_GENERATION_METHOD"},
    }},
    {"Controls", {
        {"Controller layout", "AC_PAD_LAYOUT"}, {"Button prompts", "AC_PROMPTS"},
        {"Motion controls", "AC_MOTION"}, {"Trigger rumble", "AC_RUMBLE_TRIGGERS"},
        {"Rumble strength", "AC_RUMBLE_STRENGTH", "0|25|50|75|100|130|150|200|250|300"},
    }},
    {"Audio", {
        {"Master volume", "AC_VOLUME", "0|10|20|30|40|50|60|70|80|90|100"}, {"Speaker output", "AC_AUDIO_OUTPUT"},
    }},
};
static constexpr int group_count = sizeof groups / sizeof groups[0];
static int group_index;

static std::string setting_label(const Setting &row) {
    std::string value = cfg_value(row.key);
    if (!strcmp(row.key, "AC_ASPECT")) {
        if (value == "expand") return "Expand view";
        return value == "stretch" ? "Stretch to fill" : "Keep aspect ratio";
    }
    if (!strcmp(row.key, "AC_HUD_AREA")) {
        if (value == "center") return "Centered 16:9";
        if (value == "inset") return "Centered 90%";
        return "Picture edges";
    }
    if (value == "gi") return "High + bounce light";
    if (value == "full" && !strcmp(row.key, "AC_RT")) return "Shadows + light";
    const char *choices = cfg_meta(row.key)->values;
    if (choices && !strcmp(choices, "0|1"))
        return value == "0" ? "Off" : "On";
    if (value == "fifo") return "VSync";
    if (value == "dlss") return "DLSS";
    if (value == "xess") return "XeSS";
    if (value == "fsr3") return "FSR 3";
    if (value == "smaa") return "SMAA";
    if (value == "ultra_performance") return "Ultra performance";
    if (!value.empty() && value[0] >= 'a' && value[0] <= 'z') value[0] -= 'a' - 'A';
    return value;
}

static void change_setting(const Setting &row, int direction) {
    if (cfg_from_env(row.key)) return;
    std::vector<std::string> values;
    if (!strcmp(row.key, "AC_WINDOW_SIZE")) {
        for (const auto &size : kWindowSizes)
            values.push_back(std::to_string(size[0]) + "x" + std::to_string(size[1]));
    } else {
        std::string choices = row.choices ? row.choices : cfg_meta(row.key)->values;
        size_t first = 0;
        for (;;) {
            size_t end = choices.find('|', first);
            values.push_back(choices.substr(first, end - first));
            if (end == std::string::npos) break;
            first = end + 1;
        }
    }
    const char *now = cfg_value(row.key);
    if (!strcmp(row.key, "AC_ASPECT") && !strcmp(now, "wide")) now = "fit";
    const auto current = std::find(values.begin(), values.end(), now);
    int count = (int)values.size();
    int index = current == values.end() ? (direction > 0 ? 0 : count - 1)
                                       : ((int)(current - values.begin()) + direction + count) % count;
    cfg_set(row.key, values[index].c_str());
    if (!cfg_save()) {
        cfg_init(); // show the on-disk value again
        ask("Settings could not be saved", "Check write access to tacticbunnies.ini in the launcher folder.",
            {{"OK", close_question}});
    }
}

static std::vector<Item> items() {
    if (screen == SETTINGS) {
        std::vector<Item> result;
        for (int i = 0; i < group_count; i++)
            result.push_back({groups[i].name, [i] { group_index = i; focus[SETTINGS] = group_count; }});
        for (const Setting &row : groups[group_index].rows)
            result.push_back({row.name, [&row] { change_setting(row, 1); }});
        result.push_back({"Back", [] { screen = HOME; }});
        return result;
    }
    if (screen == FILES) {
        std::vector<Item> r;
        for (const Vendor &v : vendors) r.push_back({v.name, [&v] { ask_vendor(v); }});
        r.push_back({"Back", [] { screen = HOME; }});
        return r;
    }
    if (screen == JOB) {
        if (!J.running) return {{"Back", [] { look(), screen = HOME; }}};
        return {{"Stop", [] {
            ask("Stop this work?", "What is finished so far is kept: starting it again continues from there.",
                {{"Keep going", close_question}, {"Stop", stop_job}});
        }}};
    }
    return {
        {"Play", [] { start_game(L""); }},
        {"Settings", [] { cfg_init(); group_index = 0; focus[SETTINGS] = group_count; screen = SETTINGS; }},
        {"Update build", [] { if (!no_project()) run("Update build", python(L"tools/dev_build.py --progress"), root); }},
        {"Compile build", [] {
            if (no_project()) return;
            ask("Compile everything again?", "The whole game is made again from your dump. It takes long and uses the processor fully: "
                "keep the PC plugged in. Your saves and settings are not touched.",
                {{"Start", [] { run("Compile build", python(L"tools/dev_build.py --full --progress"), root); }}, {"Cancel", close_question}});
        }},
        {"Compile shaders", [] {
            if (has_game) run("Compile shaders", quoted(dir / "tacticbunnies.exe") + L" --compile-shaders", dir);
            else no_game();
        }},
        {"Upscaler files", [] { screen = FILES, focus[FILES] = 0; }},
        {"Quit", ask_quit},
    };
}

static std::string info(int i) {
    switch (i) {
    case 0: return has_game ? "Start the game.\n\nBuild of " + built : "There is no build yet. Choose \"Compile build\" first.";
    case 1: return "Change display, graphics, upscaling, controls and audio. Changes save automatically.\n\nPress F1 in the game for all settings and input remapping.";
    case 2: return "Compile only the source files that changed, for example after an edit or a new copy of the project.\n\n" +
                   (root.empty() ? "Not available: the project folder is not here."
                    : newer ? std::to_string(newer) + (newer == 1 ? " source file is" : " source files are") + " newer than this build."
                            : std::string("This build is up to date with the source on this PC.")) +
                   "\n\nThis project has no online releases: nothing is fetched from the internet.";
    case 3: return "Make the whole game again from your dump: translate the game code, then compile all of it. "
                   "This takes about 20 minutes.\n\nUse it when there is "
                   "no build yet or when a build is broken. It can be stopped and continued.";
    case 4: return "Prepare every known shader for the graphics card in use, so that the game does not do it while you play.\n\nDo it once "
                   "per graphics card, also after switching between the built-in and an external one. It takes about ten minutes and can "
                   "be stopped and continued.";
    case 5: {
        std::string s = "The DLLs of the upscalers, downloaded from their makers.\n";
        for (const Vendor &v : vendors) s += std::string("\n") + v.name + ": " + (there(v) ? "installed" : "not installed");
        return s;
    }
    default: return "Close the launcher.";
    }
}

struct Hit { float x, y, w, h; int i; bool previous = false; };
static std::vector<Hit> hits;               // what the mouse can reach this frame

static void button(float x, float y, float w, float h, const std::string &s, int i, bool on) {
    box(x + 5, y + 6, w, h, NAVY);          // a hard shadow
    box(x, y, w, h, on ? YELLOW : WHITE);
    frame(x, y, w, h, NAVY, on ? 5 : 3);
    if (on) dl->AddTriangleFilled(P(x + 16, y + h / 2 - 9), P(x + 30, y + h / 2), P(x + 16, y + h / 2 + 9), NAVY);
    text(f_head, x + 42, y + h / 2 - 18, NAVY, s);
    hits.push_back({x, y, w, h, i});
}

static void shoulder_icon(float x, float y, bool right) {
    // Mirrored silhouettes distinguish the two shoulder buttons at small sizes.
    const float edge = right ? x + 45 : x;
    const float sign = right ? -1 : 1;
    ImVec2 outline[] = {P(edge, y + 10), P(edge + sign * 9, y + 3), P(edge + sign * 21, y),
                        P(edge + sign * 45, y), P(edge + sign * 45, y + 25), P(edge, y + 25)};
    if (right) std::reverse(std::begin(outline), std::end(outline));
    dl->AddConvexPolyFilled(outline, 6, WHITE);
    const char *label = right ? "RB" : "LB";
    text(f_body, x + (45 - width(f_body, label)) / 2, y - 1, NAVY, label);
}

static void dpad_icon(float x, float y, bool horizontal) {
    const ImU32 dim = IM_COL32(114, 131, 166, 255);
    box(x + 11, y, 12, 34, horizontal ? dim : WHITE, 2);
    box(x, y + 11, 34, 12, horizontal ? WHITE : dim, 2);
    box(x + 11, y + 11, 12, 12, dim, 0);
}

enum class Glyph { Bumpers, UpDown, LeftRight, A, B, Scroll, BothButtons };
struct Prompt { Glyph glyph; const char *action; int item = -1; };

static void round_icon(float x, const char *label, ImU32 fill) {
    dl->AddCircleFilled(P(x + 17, 668), 17 * S, fill);
    dl->AddCircle(P(x + 17, 668), 17 * S, WHITE, 0, 2 * S);
    text(f_body, x + 17 - width(f_body, label) / 2, 655, WHITE, label);
}

static void legend(std::initializer_list<Prompt> prompts, int focused = -1) {
    constexpr ImU32 green = IM_COL32(33, 119, 71, 255), red = IM_COL32(194, 49, 64, 255);
    box(40, 640, 1200, 56, NAVY, 16);
    const float cell = 1200.f / (float)prompts.size();
    float center = 40 + cell / 2;
    for (const Prompt &p : prompts) {
        float icons = 34;
        if (p.glyph == Glyph::Bumpers) icons = 95;
        if (p.glyph == Glyph::Scroll || p.glyph == Glyph::BothButtons) icons = 76;
        const float w = icons + 14 + width(f_body, p.action), x = center - w / 2;
        switch (p.glyph) {
        case Glyph::Bumpers: shoulder_icon(x, 655, false); shoulder_icon(x + 50, 655, true); break;
        case Glyph::UpDown: dpad_icon(x, 651, false); break;
        case Glyph::LeftRight: dpad_icon(x, 651, true); break;
        case Glyph::A: round_icon(x, "A", green); break;
        case Glyph::B: round_icon(x, "B", red); break;
        case Glyph::Scroll: dpad_icon(x, 651, false); round_icon(x + 42, "R", GREY); break;
        case Glyph::BothButtons: round_icon(x, "A", green); round_icon(x + 42, "B", red); break;
        }
        text(f_body, x + icons + 14, 654, WHITE, p.action);
        if (p.item >= 0) {
            if (focused == p.item) frame(x - 12, 646, w + 24, 44, YELLOW, 3, 12);
            hits.push_back({x - 12, 646, w + 24, 44, p.item});
        }
        center += cell;
    }
}

static void card(float x, float y, float w, float h) {
    box(x + 7, y + 8, w, h, NAVY, 20);
    box(x, y, w, h, PAPER, 20);
    frame(x, y, w, h, NAVY, 4, 20);
}

static void draw() {
    hits.clear();
    const std::vector<Item> it = items();
    int &f = focus[screen];
    f = std::clamp(f, 0, (int)it.size() - 1);
    const bool top = !Q.open;
    const char *title = screen == SETTINGS ? "SETTINGS" : "TACTICBUNNIES";
    text(f_title, 44, 20, NAVY, title);
    text(f_title, 40, 16, WHITE, title);
    if (screen == HOME) {
        for (int i = 0; i < (int)it.size(); i++) button(40, 116 + (float)i * 76, 380, 60, it[(size_t)i].label, i, top && i == f);
        card(470, 116, 770, 320);
        text(f_head, 500, 138, NAVY, it[(size_t)f].label);
        text(f_body, 500, 186, NAVY, info(f), 710);
        if (cache_status == CACHE_FALLBACK) {
            card(470, 448, 770, 178);
            text(f_head, 500, 460, NAVY, "Using a backup shader cache");
            text(f_body, 500, 500, NAVY, "The original folder failed a read/write check. Shaders will be stored in "
                 "%LOCALAPPDATA%\\TacticBunnies\\shader-cache and may compile again on first use.", 710);
        } else if (cache_status == CACHE_UNAVAILABLE) {
            card(470, 448, 770, 178);
            text(f_head, 500, 460, RED, "Shader cache unavailable");
            text(f_body, 500, 500, NAVY, "Both shader cache folders failed a read/write check. Check free space and folder permissions. "
                 "Some shaders may fail to compile.", 710);
        }
    } else if (screen == SETTINGS) {
        const float gap = 12, tab_width = (1200 - gap * (group_count - 1)) / group_count;
        for (int i = 0; i < group_count; i++) {
            const float x = 40 + i * (tab_width + gap);
            box(x + 4, 103, tab_width, 54, NAVY, 12);
            box(x, 98, tab_width, 54, i == group_index ? YELLOW : WHITE, 12);
            frame(x, 98, tab_width, 54, NAVY, 3, 12);
            if (top && f == i) frame(x + 6, 104, tab_width - 12, 42, NAVY, 2, 8);
            text(f_head, x + (tab_width - width(f_head, groups[i].name)) / 2, 106, NAVY, groups[i].name);
            hits.push_back({x, 98, tab_width, 54, i});
        }
        card(40, 178, 1200, 435);
        const SettingsGroup &group = groups[group_index];
        for (int i = 0; i < (int)group.rows.size(); i++) {
            const Setting &row = group.rows[i];
            const int index = group_count + i;
            const float y = 195 + i * 57.f;
            const bool locked = cfg_from_env(row.key);
            if (top && f == index) box(60, y, 1160, 51, YELLOW, 10);
            const ImU32 ink = locked ? GREY : NAVY;
            text(f_body, 85, y + 10, ink, row.name);
            const std::string value = setting_label(row);
            text(f_body, 1018 - width(f_body, value) / 2, y + 10, ink, value);
            if (locked) {
                text(f_body, 1160, y + 10, GREY, "Env");
            } else {
                text(f_head, 842, y + 5, NAVY, "<");
                text(f_head, 1170, y + 5, NAVY, ">");
                hits.push_back({818, y, 74, 51, index, true});
            }
            hits.push_back({60, y, 1160, 51, index});
        }
    } else if (screen == FILES) {
        for (int i = 0; i < 3; i++) {
            const float y = 116 + (float)i * 142;
            card(40, y, 1200, 118);
            if (top && i == f) box(40, y, 1200, 118, YELLOW, 20), frame(40, y, 1200, 118, NAVY, 5, 20);
            text(f_head, 70, y + 14, NAVY, vendors[i].name);
            text(f_body, 70, y + 52, NAVY, vendors[i].note, 840);
            const std::string s = there(vendors[i]) ? "Installed" : std::string("Get it, ") + vendors[i].size;
            text(f_head, 1210 - width(f_head, s), y + 40, NAVY, s);
            hits.push_back({40, y, 1200, 118, i});
        }
        button(40, 556, 380, 60, it[3].label, 3, top && f == 3);
    } else {
        std::lock_guard l(J.m);
        const bool run = J.running;
        card(40, 116, 1200, 450);
        text(f_head, 70, 134, NAVY, J.title);
        const Uint64 sec = ((run ? SDL_GetTicks() : J.t1) - J.t0) / 1000;
        char b[96];
        snprintf(b, sizeof b, "%d:%02d", (int)(sec / 60), (int)(sec % 60));
        text(f_head, 1210 - width(f_head, b), 134, NAVY, b);
        const bool ok = !run && !J.code;
        const float part = ok ? 1 : J.total ? (float)J.done / (float)J.total : 0;
        std::string s = run ? J.phase : ok ? "Finished." : J.stopped ? "Stopped. Start it again to continue." : "It did not finish. The last lines say why.";
        if (run && J.total) snprintf(b, sizeof b, ": %d of %d", J.done, J.total), s += b;
        text(f_body, 70, 176, run || ok || J.stopped ? NAVY : RED, s, 1140);
        box(70, 212, 1140, 26, IM_COL32(214, 222, 240, 255), 13);
        if (part > 0) box(70, 212, std::max(26.f, 1140 * part), 26, ok ? IM_COL32(38, 150, 66, 255) : IM_COL32(40, 120, 215, 255), 13);
        frame(70, 212, 1140, 26, NAVY, 3, 13);
        const int rows = 10, n = (int)J.lines.size();
        log_scroll = std::clamp(log_scroll, 0.f, (float)std::max(0, n - rows));
        const int first = std::max(0, n - rows - (int)log_scroll);
        dl->PushClipRect(P(70, 250), P(1210, 558), true);
        for (int i = first; i < std::min(n, first + rows); i++) text(f_body, 70, 250 + (float)(i - first) * 30, GREY, J.lines[(size_t)i]);
        dl->PopClipRect();
        button(40, 572, 380, 60, it[0].label, 0, top);
    }
    if (Q.open) {
        hits.clear();                       // nothing behind the question takes the mouse
        dl->AddRectFilled({0, 0}, {OX * 2 + W * S, OY * 2 + H * S}, IM_COL32(10, 18, 50, 170));
        card(240, 170, 800, 370);
        text(f_head, 274, 194, NAVY, Q.title);
        text(f_body, 274, 244, NAVY, Q.body, 732);
        const float bw = (732 - 16 * (float)(Q.items.size() - 1)) / (float)std::max<size_t>(Q.items.size(), 2);
        for (int i = 0; i < (int)Q.items.size(); i++) {
            const float x = 274 + (float)i * (bw + 16);
            const bool on = i == Q.focus;
            box(x + 5, 446, bw, 60, NAVY), box(x, 440, bw, 60, on ? YELLOW : WHITE), frame(x, 440, bw, 60, NAVY, on ? 5 : 3);
            const std::string &s = Q.items[(size_t)i].label;
            text(f_body, x + (bw - width(f_body, s)) / 2, 454, NAVY, s);
            hits.push_back({x, 440, bw, 60, i});
        }
        if (Q.items.size() == 1) legend({{Glyph::BothButtons, "Close"}});
        else legend({{Glyph::LeftRight, "Choose"}, {Glyph::A, "Select"}, {Glyph::B, "Cancel"}});
    } else if (screen == SETTINGS) {
        legend({{Glyph::Bumpers, "Switch tab"}, {Glyph::UpDown, "Select setting"},
                {Glyph::LeftRight, "Change value"}, {Glyph::B, "Back", (int)it.size() - 1}}, f);
    } else if (screen == JOB) {
        legend({{Glyph::Scroll, "Scroll log"}, {Glyph::BothButtons, it[0].label.c_str()}});
    } else {
        legend({{Glyph::UpDown, "Choose"}, {Glyph::A, "Select"}, {Glyph::B, screen == HOME ? "Quit" : "Back"}});
    }
}

// ---- input

enum Key { K_UP, K_DOWN, K_LEFT, K_RIGHT, K_A, K_B, K_PREV, K_NEXT, K_N };

static void key(Key k) {
    if (k == K_PREV || k == K_NEXT) {
        if (screen == SETTINGS && !Q.open) {
            group_index = (group_index + (k == K_NEXT ? 1 : group_count - 1)) % group_count;
            focus[SETTINGS] = group_count;
            hits.clear();
        }
        return;
    }
    if (Q.open) {
        const int n = (int)Q.items.size();
        if (k == K_LEFT || k == K_UP) Q.focus = (Q.focus + n - 1) % n;
        else if (k == K_RIGHT || k == K_DOWN) Q.focus = (Q.focus + 1) % n;
        else if (k == K_B) close_question();
        else { const auto act = Q.items[(size_t)Q.focus].act; act(); }   // a copy: the action may ask something else
        return;
    }
    const std::vector<Item> it = items();
    const int n = (int)it.size();
    int &f = focus[screen];
    if (screen == SETTINGS && f < group_count && k >= K_UP && k <= K_RIGHT) {
        if (k == K_UP) f = n - 1;
        else if (k == K_DOWN) { group_index = f; f = group_count; }
        else { f = (f + (k == K_LEFT ? group_count - 1 : 1)) % group_count; group_index = f; }
        hits.clear();
    }
    else if (screen == SETTINGS && k == K_UP && f == group_count) f = group_index;
    else if (screen == SETTINGS && k == K_DOWN && f == n - 1) f = group_index;
    else if (k == K_B) it.back().act();          // the last one is Back, Stop or Quit
    else if (k == K_A) it[(size_t)std::clamp(f, 0, n - 1)].act();
    else if (screen == SETTINGS && (k == K_LEFT || k == K_RIGHT) && f >= group_count && f < n - 1)
        change_setting(groups[group_index].rows[f - group_count], k == K_LEFT ? -1 : 1);
    else if (screen == JOB) log_scroll += k == K_UP ? 3 : k == K_DOWN ? -3 : 0;
    else if (k == K_UP) f = (f + n - 1) % n;
    else if (k == K_DOWN) f = (f + 1) % n;
}

static void mouse(float x, float y, bool click) {
    for (const Hit &h : hits) {
        const ImVec2 a = P(h.x, h.y), b = P(h.x + h.w, h.y + h.h);
        if (x < a.x || y < a.y || x >= b.x || y >= b.y) continue;
        (Q.open ? Q.focus : focus[screen]) = h.i;
        if (click) {
            key(h.previous ? K_LEFT : K_A);
            hits.clear(); // the action can replace the page before the next mouse event
        }
        return;
    }
}

// The D-pad and the left stick, with repeat; the right stick scrolls the log.
static void pads() {
    static Uint64 next[K_N];
    static bool held[K_N];
    bool now[K_N] = {};
    int n = 0;
    float scroll = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; i < n; i++) {
        SDL_Gamepad *g = SDL_GetGamepadFromID(ids[i]);
        if (!g) continue;
        auto ax = [&](SDL_GamepadAxis a) { return (float)SDL_GetGamepadAxis(g, a) / 32768; };
        const float x = ax(SDL_GAMEPAD_AXIS_LEFTX), y = ax(SDL_GAMEPAD_AXIS_LEFTY), r = ax(SDL_GAMEPAD_AXIS_RIGHTY);
        now[K_UP] |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_DPAD_UP) || y < -0.6f;
        now[K_DOWN] |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_DPAD_DOWN) || y > 0.6f;
        now[K_LEFT] |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_DPAD_LEFT) || x < -0.6f;
        now[K_RIGHT] |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || x > 0.6f;
        now[K_A] |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_SOUTH);
        now[K_B] |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_EAST);
        now[K_PREV] |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
        now[K_NEXT] |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
        if (fabsf(r) > 0.2f) scroll = r;
    }
    SDL_free(ids);
    log_scroll -= scroll * 0.6f;
    const Uint64 t = SDL_GetTicks();
    const bool active = SDL_GetWindowFlags(win) & SDL_WINDOW_INPUT_FOCUS;
    for (int k = 0; k < K_N; k++) {
        if (now[k] && active && (!held[k] || (k < K_A && t >= next[k]))) next[k] = t + (held[k] ? 110 : 400), key((Key)k);
        held[k] = now[k];
    }
}

static void test_step() {
    static const char *t = SDL_getenv("KB_LAUNCHER_TEST");
    static int wait = 30;
    if (!t || !*t || wait-- > 0) return;
    if (!strncmp(t, "DONE", 4) && J.running) return;   // the next key when the work has ended
    wait = 10;
    const std::string s(t, strcspn(t, ","));
    t += s.size() + (t[s.size()] == ',');
    static const char *const names[] = {"UP", "DOWN", "LEFT", "RIGHT", "A", "B", "PREV", "NEXT"};
    for (int i = 0; i < K_N; i++)
        if (s == names[i]) key((Key)i);
    if (s.rfind("WAIT", 0) == 0) wait = atoi(s.c_str() + 4);
    if (s == "QUIT") quit = true;
    if (s.rfind("SHOT=", 0) == 0)
        if (SDL_Surface *p = SDL_RenderReadPixels(ren, nullptr)) SDL_SaveBMP(p, s.c_str() + 5), SDL_DestroySurface(p);
}

static void check_parser() {
    int a = 0, b = 0;
    bool ok = parse_progress("[12/300] CC x.c", &a, &b) && a == 12 && b == 300;
    ok &= parse_progress("gfx_shader: prewarm: 105 of 7490 shaders, 104 translated", &a, &b) && a == 105 && b == 7490;
    ok &= !parse_progress("prewarm: 7490 shaders named (6474 not available)", &a, &b) && !parse_progress("", &a, &b);
    if (!ok) exit(99);
}

int main(int, char **) {
    if (SDL_getenv("KB_LAUNCHER_TEST")) check_parser();
    wchar_t me[4096];
    GetModuleFileNameW(nullptr, me, 4096);
    dir = fs::path(me).parent_path();
    std::error_code ec;
    fs::remove(dir / "launcher.old.exe", ec);   // what an update from inside the launcher left (tools/dev_build.py)
    root = dir.parent_path().parent_path();
    if (!fs::exists(root / "tools/dev_build.py", ec) || !fs::exists(root / "toolchain/python/python.exe", ec)) root.clear();

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Launcher", SDL_GetError(), nullptr);
        return 1;
    }
    const float ds = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    SDL_Rect u = {0, 0, 1280, 720};
    SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &u);
    const float s = std::min({ds > 0 ? ds : 1, (float)u.w * 0.92f / W, (float)u.h * 0.88f / H});
    if (!SDL_CreateWindowAndRenderer("TacticBunnies Launcher", (int)(W * s), (int)(H * s),
                                     SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY, &win, &ren)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Launcher", SDL_GetError(), nullptr);
        return 1;
    }
    SDL_SetWindowMinimumSize(win, 640, 360);
    SDL_SetRenderVSync(ren, 1);
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::GetIO().BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
    look();
    cfg_init();
    const char *cache = cfg_get("AC_SHADER_CACHE");
    std::thread checker(check_folder, cache && *cache ? dir / fs::path(reinterpret_cast<const char8_t *>(cache)) : dir / L"shader-cache");

    while (!quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            const float den = SDL_GetWindowPixelDensity(win);
            if (e.type == SDL_EVENT_QUIT) ask_quit();
            else if (e.type == SDL_EVENT_GAMEPAD_ADDED) SDL_OpenGamepad(e.gdevice.which);
            else if (e.type == SDL_EVENT_GAMEPAD_REMOVED) SDL_CloseGamepad(SDL_GetGamepadFromID(e.gdevice.which));
            else if (e.type == SDL_EVENT_MOUSE_MOTION) mouse(e.motion.x * den, e.motion.y * den, false);
            else if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button == SDL_BUTTON_LEFT) mouse(e.button.x * den, e.button.y * den, true);
            else if (e.type == SDL_EVENT_MOUSE_WHEEL) log_scroll += e.wheel.y * 3;
            else if (e.type == SDL_EVENT_KEY_DOWN) {
                const SDL_Keycode k = e.key.key;
                if (k == SDLK_UP) key(K_UP);
                else if (k == SDLK_DOWN) key(K_DOWN);
                else if (k == SDLK_LEFT) key(K_LEFT);
                else if (k == SDLK_RIGHT) key(K_RIGHT);
                else if (k == SDLK_Q && !e.key.repeat) key(K_PREV);
                else if (k == SDLK_E && !e.key.repeat) key(K_NEXT);
                else if (k == SDLK_TAB) key(e.key.mod & SDL_KMOD_SHIFT ? K_UP : K_DOWN);
                else if (!e.key.repeat && (k == SDLK_RETURN || k == SDLK_KP_ENTER || k == SDLK_SPACE)) key(K_A);
                else if (!e.key.repeat && k == SDLK_ESCAPE) key(K_B);
            }
        }
        pads();
        int w = 0, h = 0;
        SDL_GetRenderOutputSize(ren, &w, &h);
        if (w < 1 || h < 1 || SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED) { SDL_Delay(50); continue; }
        S = std::min((float)w / W, (float)h / H), OX = ((float)w - W * S) / 2, OY = ((float)h - H * S) / 2;
        fonts();
        ImGui::GetIO().DisplaySize = {(float)w, (float)h};
        ImGui::NewFrame();
        dl = ImGui::GetBackgroundDrawList();
        background((float)w, (float)h);
        draw();
        ImGui::Render();
        render(ImGui::GetDrawData());
        test_step();                        // before the present: it reads this frame
        SDL_RenderPresent(ren);
    }
    if (J.group) TerminateJobObject(J.group, 1);
    if (J.reader.joinable()) J.reader.join();
    checker.join();
    SDL_Quit();
    return 0;
}
