// "TacticBunnies Launcher.exe": starts the game, updates and compiles the build, compiles the shaders and downloads the
// upscaler DLLs. SDL3 for the window and the controller, Dear ImGui's draw lists for the picture. Built by
// tools/dev_build.py into build/mrkb/; the build jobs need the project folder two levels up, the rest only the game.
//
// Up/down choose (left/right too in a question), A/Enter acts, B/Esc goes one step back. On the settings page LB/RB (Q/E)
// switch the tabs, which the d-pad never reaches, and left/right change the value; the right stick scrolls the log. The
// mouse hovers and clicks all of it, the button prompts included. The look is the game's own menus, in its own fonts when
// tools/dev_build.py could take them from the dump. KB_LAUNCHER_TEST="DOWN,A,WAIT60,DONE,CLICK:x:y,SHOT=x.bmp,QUIT" acts by
// itself, one step every ten frames (docs/building.md).
#include <SDL3/SDL.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cctype>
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
// The colours of the game's own menus: its main menu bands, option rows, question box and button prompts.
static constexpr ImU32 BLUE = IM_COL32(0, 81, 181, 255), CYAN = IM_COL32(0, 182, 255, 255), SKY = IM_COL32(200, 239, 255, 255),
                       INK = IM_COL32(0, 98, 196, 255), NAVY = IM_COL32(26, 38, 92, 255), WHITE = IM_COL32(255, 255, 255, 255),
                       YELLOW = IM_COL32(255, 210, 0, 255), RED = IM_COL32(206, 28, 48, 255), GREY = IM_COL32(150, 176, 222, 255),
                       GREEN = IM_COL32(48, 184, 72, 255);

static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *font_tex;
static ImFont *f_title, *f_menu, *f_head, *f_body, *f_small;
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

// ---- drawing, in the look of the game's own menus: blue bands that break into squares, white pills, light blue boxes

static float LX, RX;                        // the window's left and right edge in layout units (wider than 16:9)
static ImVec2 mouse_at = {-1, -1};          // pixels

static ImVec2 P(float x, float y) { return {OX + x * S, OY + y * S}; }
static void box(float x, float y, float w, float h, ImU32 c, float r = 0) { dl->AddRectFilled(P(x, y), P(x + w, y + h), c, r * S); }
static void frame(float x, float y, float w, float h, ImU32 c, float t, float r = 0) {
    dl->AddRect(P(x, y), P(x + w, y + h), c, r * S, 0, t * S);
}
static void text(ImFont *f, float x, float y, ImU32 c, const std::string &s, float wrap = 0) {
    dl->AddText(f, f->FontSize, P(x, y), c, s.data(), s.data() + s.size(), wrap * S);
}
static float width(ImFont *f, const std::string &s) { return f->CalcTextSizeA(f->FontSize, FLT_MAX, 0, s.c_str()).x / S; }
static float height(ImFont *f, const std::string &s, float wrap) {
    return f->CalcTextSizeA(f->FontSize, FLT_MAX, wrap * S, s.c_str()).y / S;
}
static float mid(ImFont *f, float cy) { return cy - f->FontSize / S / 2; }   // the top of a line centred on cy
static std::string up(std::string s) {
    for (char &c : s) c = (char)toupper((unsigned char)c);
    return s;
}
static bool over(float x, float y, float w, float h) {
    const ImVec2 a = P(x, y), b = P(x + w, y + h);
    return mouse_at.x >= a.x && mouse_at.y >= a.y && mouse_at.x < b.x && mouse_at.y < b.y;
}

// What the mouse reaches this frame: hovering moves the focus to `focus` (-1: none), a click runs `click`.
struct Hit { float x, y, w, h; int focus; std::function<void()> click; };
static std::vector<Hit> hits;
static void hit(float x, float y, float w, float h, int focus, std::function<void()> click) {
    hits.push_back({x, y, w, h, focus, std::move(click)});
}

static void fonts() {
    if (made_for == S) return;
    made_for = S;
    ImFontAtlas *a = ImGui::GetIO().Fonts;
    a->Clear();
    wchar_t wd[MAX_PATH];
    GetWindowsDirectoryW(wd, MAX_PATH);
    // The game's own menu fonts, which tools/dev_build.py takes from the player's dump; else Windows' fonts, else Roboto.
    auto load = [&](const char *game, const char *windows, float size) {
        std::error_code ec;
        for (const fs::path &p : {dir / "fonts" / game, fs::path(wd) / "Fonts" / windows})
            if (fs::exists(p, ec))
                if (ImFont *f = a->AddFontFromFileTTF((const char *)p.u8string().c_str(), size * S)) return f;
        ImFontConfig c;
        c.FontDataOwnedByAtlas = false;
        return a->AddFontFromMemoryTTF((void *)roboto, sizeof roboto, size * S, &c);
    };
    const char *bold = "ubigametexttmp3-bold.otf";   // "Ubi Game Text", the game's menu font
    f_title = load("mario font v3 solid.otf", "seguibl.ttf", 64);
    f_menu = load(bold, "seguibl.ttf", 31), f_head = load(bold, "seguisb.ttf", 25);
    f_body = load("ubigametexttmp3.otf", "segoeui.ttf", 21), f_small = load(bold, "seguisb.ttf", 18);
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

static void tilt(int from, float deg, ImVec2 c) {   // turns what was drawn since vertex `from` around c
    const float a = deg * SDL_PI_F / 180, s = sinf(a), k = cosf(a);
    for (int i = from; i < dl->VtxBuffer.Size; i++) {
        ImVec2 &p = dl->VtxBuffer[i].pos;
        const float x = p.x - c.x, y = p.y - c.y;
        p = {c.x + x * k - y * s, c.y + x * s + y * k};
    }
}

// A page title as the game's pause menu has it: big white letters on a hard dark shadow, a yellow line under them, tilted.
static void title(const std::string &big, const std::string &small) {
    const int from = dl->VtxBuffer.Size;
    const std::string t = up(big);
    text(f_title, 36, 30, IM_COL32(8, 16, 48, 255), t);
    text(f_title, 40, 24, WHITE, t);
    text(f_head, 44, 100, YELLOW, small);
    tilt(from, -2.5f, P(40, 80));
}

// The squares a band of the game's menus breaks into at its open end: x is that end, dir the way it goes (-1 left).
static void dissolve(float x, float y, float h, int dir) {
    const int rows = std::max(1, (int)lroundf(h / 12));
    const float q = h / (float)rows;
    for (int col = 0; col < 4; col++)
        for (int row = 0; row < rows; row++)
            if ((row * 7 + col * 5 + (int)y) % 9 < 7 - col * 2)
                box(dir > 0 ? x + (float)col * q : x - (float)(col + 1) * q, y + (float)row * q, q, q,
                    IM_COL32(0, 81, 181, 210 - col * 45));
}

static void band(float x0, float x1, float y, float h, int open) {   // open: the end that breaks up, -1 left, 1 right, 0 none
    box(x0, y, x1 - x0, h, BLUE);
    box(x0, y, x1 - x0, 3, CYAN), box(x0, y + h - 4, x1 - x0, 4, CYAN);
    if (open) dissolve(open < 0 ? x0 : x1, y, h, open);
}

static void sky_box(float x, float y, float w, float h) {   // the game's question box: a wide bright edge, a dark line, light blue
    box(x, y, w, h, CYAN, 18), box(x + 6, y + 6, w - 12, h - 12, BLUE, 13), box(x + 9, y + 9, w - 18, h - 18, SKY, 11);
}

// The yellow triangle beside a value that can change; smaller ones in the key prompts.
static void arrow(float x, float cy, int dir, ImU32 col = YELLOW, float k = 1) {
    const float d = (float)dir * k;
    const ImVec2 a = P(x - 9 * d, cy - 13 * k), b = P(x + 11 * d, cy), c = P(x - 9 * d, cy + 13 * k);
    if (dir > 0) dl->AddTriangleFilled(a, b, c, col);
    else dl->AddTriangleFilled(c, b, a, col);   // clockwise either way, for the anti-aliased edge
}

// ---- button prompts: the pad's own buttons, or the keys, after what was used last

enum Pad { XBOX, PLAYSTATION, NINTENDO, KEYS };
static Pad pad = KEYS;
enum class Btn { NONE, A, B, LB, RB, BUMPERS, UPDOWN, LEFTRIGHT, RSTICK };

// One prompt icon, its left edge at x and centred on cy; returns its width. draw = false only measures.
static float glyph(float x, float cy, Btn b, bool draw = true) {
    if (b == Btn::NONE) return 0;
    if (pad == KEYS && (b == Btn::UPDOWN || b == Btn::LEFTRIGHT || b == Btn::RSTICK)) {   // a key cap with two arrows
        if (draw) {
            box(x, cy - 14, 44, 28, CYAN, 7);
            const float d = 6;
            for (int i = 0; i < 2; i++) {
                const float c = x + 22 + (i ? 8.f : -8.f);
                if (b == Btn::LEFTRIGHT) arrow(c - 2, cy, i ? 1 : -1, WHITE, 0.45f);
                else if (!i) dl->AddTriangleFilled(P(c - d, cy + 3), P(c, cy - 4), P(c + d, cy + 3), WHITE);
                else dl->AddTriangleFilled(P(c + d, cy - 3), P(c, cy + 4), P(c - d, cy - 3), WHITE);
            }
        }
        return 44;
    }
    if (pad == KEYS) {
        static const char *const keys[] = {"", "Enter", "Esc", "Q", "E", "Q  E"};
        const std::string s = keys[(int)b];
        const float w = width(f_small, s) + 18;
        if (draw) box(x, cy - 14, w, 28, CYAN, 7), text(f_small, x + 9, mid(f_small, cy), WHITE, s);
        return w;
    }
    if (b == Btn::UPDOWN || b == Btn::LEFTRIGHT) {   // a d-pad, the arms that act in full colour
        const ImU32 dim = IM_COL32(170, 222, 248, 255);
        if (draw) {
            box(x + 10, cy - 15, 10, 30, b == Btn::UPDOWN ? CYAN : dim, 2);
            box(x, cy - 5, 30, 10, b == Btn::LEFTRIGHT ? CYAN : dim, 2);
        }
        return 30;
    }
    if (b == Btn::LB || b == Btn::RB || b == Btn::BUMPERS) {
        const char *l = pad == PLAYSTATION ? "L1" : pad == NINTENDO ? "L" : "LB", *r = pad == PLAYSTATION ? "R1" : pad == NINTENDO ? "R" : "RB";
        int i = 0;
        for (const char *s : {l, r}) {
            if ((b == Btn::LB && s == r) || (b == Btn::RB && s == l)) continue;
            if (draw) box(x + (float)i * 48, cy - 13, 42, 26, CYAN, 9),
                      text(f_small, x + (float)i * 48 + 21 - width(f_small, s) / 2, mid(f_small, cy), WHITE, s);
            i++;
        }
        return (float)i * 48 - 6;
    }
    if (draw) {
        const ImVec2 c = P(x + 15, cy);
        const float k = 6 * S;
        dl->AddCircleFilled(c, 15 * S, CYAN);
        if (pad == PLAYSTATION && b == Btn::A) {
            dl->AddLine({c.x - k, c.y - k}, {c.x + k, c.y + k}, WHITE, 3 * S);
            dl->AddLine({c.x - k, c.y + k}, {c.x + k, c.y - k}, WHITE, 3 * S);
        } else if (pad == PLAYSTATION && b == Btn::B) {
            dl->AddCircle(c, 7 * S, WHITE, 0, 3 * S);
        } else {
            const char *s = b == Btn::A ? "A" : b == Btn::B ? "B" : "R";
            text(f_small, x + 15 - width(f_small, s) / 2, mid(f_small, cy), WHITE, s);
        }
    }
    return 30;
}

// A prompt as the game draws them: a white pill with a blue edge, its button and what it does. With `click` it is a
// button for the mouse too (its edge turns yellow under the pointer); `on` fills it yellow: the focused answer of a question.
static void pill(float x, float y, float w, Btn b, const std::string &label, bool icon_right, std::function<void()> click,
                 bool on = false, int focus = -1) {
    const bool hot = click && over(x, y, w, 42);
    box(x, y, w, 42, on ? YELLOW : WHITE, 21);
    frame(x, y, w, 42, on ? INK : hot ? YELLOW : CYAN, 3, 21);
    const std::string s = up(label);
    const float gw = glyph(0, 0, b, false), tw = width(f_small, s), ty = mid(f_small, y + 21);
    const ImU32 ink = on ? NAVY : INK;
    if (gw == 0) text(f_small, x + (w - tw) / 2, ty, ink, s);
    else if (icon_right) glyph(x + w - 8 - gw, y + 21, b), text(f_small, x + w - 20 - gw - tw, ty, ink, s);
    else glyph(x + 8, y + 21, b), text(f_small, x + 20 + gw, ty, ink, s);
    if (click || focus >= 0) hit(x, y, w, 42, focus, std::move(click));
}

// ---- screens

struct Item { std::string label; std::function<void()> act; };
enum Screen { HOME, FILES, JOB, SETTINGS, SCREEN_COUNT };
static Screen screen = HOME;
static int focus[SCREEN_COUNT];
static float log_scroll;                    // lines up from the end

static void cloud(float x, float y, float s) {
    static const float puffs[][3] = {{-52, 8, 28}, {-16, -12, 40}, {26, -4, 34}, {58, 10, 22}};
    for (int shade = 1; shade >= 0; shade--)    // a lilac underside, as the clouds behind the game's castle have
        for (const auto &p : puffs)
            dl->AddCircleFilled(P(x + p[0] * s, y + (p[1] + (float)shade * 7) * s), p[2] * s * S,
                                shade ? IM_COL32(205, 214, 246, 235) : IM_COL32(255, 255, 255, 240), 40);
}

static void background(float ww, float wh) {
    const ImU32 hi = IM_COL32(26, 100, 210, 255), lo = IM_COL32(150, 210, 252, 255);
    dl->AddRectFilledMultiColor({0, 0}, {ww, wh}, hi, hi, lo, lo);
    const ImVec2 c = P(1100, -120);
    for (int i = 0; i < 24; i += 2) {       // sun rays
        const float a = (float)i * SDL_PI_F / 12, b = (float)(i + 1) * SDL_PI_F / 12, r = ww + wh;
        dl->AddTriangleFilled(c, {c.x + r * cosf(a), c.y + r * sinf(a)}, {c.x + r * cosf(b), c.y + r * sinf(b)}, IM_COL32(255, 255, 255, 20));
    }
    // only where no band lies over them: a sharp cloud between two bands looks like a stripe
    cloud(960, 62, 0.8f), cloud(1205, 85, 1.1f), cloud(610, 628, 0.75f);
    if (screen == HOME) cloud(250, 500, 1.3f);
    dl->AddCircleFilled(P(1080, 1010), 420 * S, IM_COL32(60, 178, 74, 255), 96);
    dl->AddCircleFilled(P(150, 1130), 520 * S, IM_COL32(38, 150, 66, 255), 96);
    dl->AddRectFilled({0, OY + 690 * S}, {ww, wh}, IM_COL32(38, 150, 66, 255));
}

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

// What up/down move through on each page. The settings tabs are not in it: LB/RB (Q/E, the mouse) switch them.
static std::vector<Item> items() {
    if (screen == SETTINGS) {
        std::vector<Item> r;
        for (const Setting &row : groups[group_index].rows) r.push_back({row.name, [&row] { change_setting(row, 1); }});
        return r;
    }
    if (screen == FILES) {
        std::vector<Item> r;
        for (const Vendor &v : vendors) r.push_back({v.name, [&v] { ask_vendor(v); }});
        return r;
    }
    if (screen == JOB) return {};
    return {
        {"Play", [] { start_game(L""); }},
        {"Settings", [] { cfg_init(); group_index = 0; focus[SETTINGS] = 0; screen = SETTINGS; }},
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

static void tab(int d) { group_index = (group_index + d + group_count) % group_count, focus[SETTINGS] = 0; }

static void back() {                        // B, Esc and the left prompt: one step back, on every page
    if (screen == HOME) ask_quit();
    else if (screen != JOB) screen = HOME;
    else if (!J.running) look(), screen = HOME;
    else ask("Stop this work?", "What is finished so far is kept: starting it again continues from there.",
             {{"Keep going", close_question}, {"Stop", stop_job}});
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

static void draw() {
    hits.clear();
    const std::vector<Item> it = items();
    int &f = focus[screen];
    f = it.empty() ? 0 : std::clamp(f, 0, (int)it.size() - 1);
    const bool top = !Q.open;
    if (screen == HOME) {
        title("TacticBunnies", "Mario + Rabbids Kingdom Battle, on PC");
        for (int i = 0; i < (int)it.size(); i++) {   // the game's main menu: bands from the right, the chosen one longer
            const bool on = top && i == f;
            const float x = on ? 700 : 790, y = 150 + (float)i * 64;
            band(x, RX, y, 50, -1);
            text(f_menu, x + 42, mid(f_menu, y + 25), on ? YELLOW : WHITE, up(it[(size_t)i].label));
            hit(x - 40, y, RX - x + 40, 50, i, it[(size_t)i].act);
        }
        const std::string body = info(f);
        const float h = 92 + height(f_body, body, 520);
        sky_box(40, 150, 600, h);
        text(f_head, 70, 174, NAVY, it[(size_t)f].label);
        text(f_body, 70, 216, NAVY, body, 520);
        if (cache_status != CACHE_PRIMARY) {
            const bool backup = cache_status == CACHE_FALLBACK;
            const std::string s = backup ? "The original folder failed a read/write check. Shaders are stored in "
                                           "%LOCALAPPDATA%\\TacticBunnies\\shader-cache and may compile again on first use."
                                         : "Both shader cache folders failed a read/write check. Check free space and folder "
                                           "permissions. Some shaders may fail to compile.";
            const float y = 166 + h;
            sky_box(40, y, 600, 92 + height(f_body, s, 520));
            text(f_head, 70, y + 24, backup ? NAVY : RED, backup ? "Using a backup shader cache" : "Shader cache unavailable");
            text(f_body, 70, y + 66, NAVY, s, 520);
        }
        if (top) {
            pill(24, 664, 230, Btn::B, "Quit", true, back);
            pill(784, 664, 200, Btn::UPDOWN, "Choose", false, nullptr);
            pill(1000, 664, 256, Btn::A, "Select", false, it[(size_t)f].act);
        }
    } else if (screen == SETTINGS) {
        title("Settings", "Changes are saved at once. F1 in the game has every setting.");
        band(LX, RX, 140, 50, 0);           // the tabs: LB/RB, or a click; never the d-pad
        const float lw = glyph(0, 0, Btn::LB, false), rw = glyph(0, 0, Btn::RB, false), tw = 1040.f / (float)group_count;
        glyph(52, 165, Btn::LB), hit(44, 140, lw + 16, 50, -1, [] { tab(-1); });
        glyph(1228 - rw, 165, Btn::RB), hit(1220 - rw, 140, rw + 16, 50, -1, [] { tab(1); });
        for (int i = 0; i < group_count; i++) {
            const float x = 120 + (float)i * tw;
            const bool on = i == group_index, hot = top && over(x, 140, tw, 50);
            const std::string s = up(groups[i].name);
            text(f_head, x + (tw - width(f_head, s)) / 2, mid(f_head, 164), on ? YELLOW : hot ? WHITE : IM_COL32(178, 212, 255, 255), s);
            if (on) box(x + 22, 178, tw - 44, 4, YELLOW, 2);
            hit(x, 140, tw, 50, -1, [i] { group_index = i, focus[SETTINGS] = 0; });
        }
        const SettingsGroup &g = groups[group_index];
        for (int i = 0; i < (int)g.rows.size(); i++) {   // the game's options: the chosen row yellow, its value between arrows
            const Setting &row = g.rows[(size_t)i];
            const bool on = top && i == f, locked = cfg_from_env(row.key);
            const float y = 206 + (float)i * 56, x1 = on ? 1110 : 1050, cy = y + 23;
            band(LX, x1, y, 46, 1);
            text(f_head, 60, mid(f_head, cy), locked ? GREY : on ? YELLOW : WHITE, up(row.name));
            std::string v = setting_label(row);
            v = (isdigit((unsigned char)v[0]) ? v : up(v)) + (locked ? "  (SET BY ENVIRONMENT)" : "");   // 1920x1200 stays as it is
            text(f_head, 850 - width(f_head, v) / 2, mid(f_head, cy), locked ? GREY : WHITE, v);
            if (!locked) {
                if (on) arrow(672, cy, -1), arrow(1028, cy, 1);
                hit(640, y, 70, 46, i, [&row] { change_setting(row, -1); });
                hit(990, y, 70, 46, i, [&row] { change_setting(row, 1); });
            }
            hit(LX, y, x1 - LX, 46, i, [&row] { change_setting(row, 1); });
        }
        if (top) {
            pill(24, 664, 200, Btn::B, "Back", true, back);
            pill(240, 664, 260, Btn::BUMPERS, "Switch tab", false, [] { tab(1); });
            pill(784, 664, 200, Btn::UPDOWN, "Choose", false, nullptr);
            pill(1000, 664, 256, Btn::LEFTRIGHT, "Change", false, nullptr);
        }
    } else if (screen == FILES) {
        title("Upscaler files", "Downloaded from their makers when you ask for them");
        for (int i = 0; i < 3; i++) {
            const Vendor &v = vendors[i];
            const bool on = top && i == f, got = there(v);
            const float y = 160 + (float)i * 128, x1 = on ? 1180 : 1120;
            band(LX, x1, y, 110, 1);
            text(f_menu, 60, y + 14, on ? YELLOW : WHITE, up(v.name));
            text(f_body, 60, y + 56, WHITE, v.note, 820);
            const std::string s = got ? "INSTALLED" : up(std::string("Get it, ") + v.size);
            text(f_head, x1 - 50 - width(f_head, s), y + 18, got ? IM_COL32(150, 240, 160, 255) : on ? YELLOW : WHITE, s);
            hit(LX, y, x1 - LX, 110, i, [&v] { ask_vendor(v); });
        }
        if (top) {
            pill(24, 664, 200, Btn::B, "Back", true, back);
            pill(784, 664, 200, Btn::UPDOWN, "Choose", false, nullptr);
            pill(1000, 664, 256, Btn::A, "Select", false, it[(size_t)f].act);
        }
    } else {
        std::lock_guard l(J.m);
        const bool run = J.running, ok = !run && !J.code;
        title(run ? "Working" : ok ? "Finished" : J.stopped ? "Stopped" : "Did not finish", J.title);
        sky_box(40, 150, 1200, 490);
        const Uint64 sec = ((run ? SDL_GetTicks() : J.t1) - J.t0) / 1000;
        char b[96];
        snprintf(b, sizeof b, "%d:%02d", (int)(sec / 60), (int)(sec % 60));
        text(f_head, 1210 - width(f_head, b), 172, NAVY, b);
        std::string s = run ? J.phase : ok ? "Finished." : J.stopped ? "Stopped. Start it again to continue." : "It did not finish. The last lines say why.";
        if (run && J.total) snprintf(b, sizeof b, ": %d of %d", J.done, J.total), s += b;
        text(f_head, 70, 172, run || ok || J.stopped ? NAVY : RED, s, 1040);
        const float part = ok ? 1 : J.total ? (float)J.done / (float)J.total : 0;
        box(70, 214, 1140, 24, BLUE, 12);
        if (part > 0) box(70, 214, std::max(24.f, 1140 * part), 24, ok ? GREEN : YELLOW, 12);
        frame(70, 214, 1140, 24, CYAN, 2, 12);
        const int rows = 12, n = (int)J.lines.size();
        log_scroll = std::clamp(log_scroll, 0.f, (float)std::max(0, n - rows));
        const int first = std::max(0, n - rows - (int)log_scroll);
        dl->PushClipRect(P(70, 250), P(1210, 610), true);
        for (int i = first; i < std::min(n, first + rows); i++) text(f_small, 70, 254 + (float)(i - first) * 29, NAVY, J.lines[(size_t)i]);
        dl->PopClipRect();
        if (top) {
            pill(24, 664, 230, Btn::B, run ? "Stop" : "Back", true, back);
            pill(1000, 664, 256, Btn::RSTICK, "Scroll the log", false, nullptr);
        }
    }
    if (Q.open) {                           // the game's question box; its answers are the only thing left to reach
        hits.clear();
        dl->AddRectFilled({0, 0}, {OX * 2 + W * S, OY * 2 + H * S}, IM_COL32(4, 10, 40, 165));
        const int n = (int)Q.items.size();
        std::vector<float> need;
        float sum = 16 * (float)(n - 1);
        const float icon = std::max(glyph(0, 0, Btn::A, false), glyph(0, 0, Btn::B, false));   // Enter is wider than A
        for (const Item &a : Q.items) need.push_back(width(f_small, up(a.label)) + icon + 46), sum += need.back();
        const bool stack = sum > 800;       // answers too long for one row go under each other
        const float bh = 112 + height(f_body, Q.body, 680), y = 330 - (bh + 18 + (stack ? (float)n * 54 : 42)) / 2;
        sky_box(240, y, 800, bh);
        text(f_head, 276, y + 30, NAVY, Q.title);
        text(f_body, 276, y + 74, NAVY, Q.body, 680);
        float x = 240;
        for (int i = 0; i < n; i++) {
            const bool on = i == Q.focus;
            const Btn b = on ? Btn::A : i == n - 1 && n > 1 ? Btn::B : Btn::NONE;
            const float w = stack ? 800 : need[(size_t)i] + (800 - sum) / (float)n;
            pill(x, y + bh + 18 + (stack ? (float)i * 54 : 0), w, b, Q.items[(size_t)i].label, false, Q.items[(size_t)i].act, on, i);
            if (!stack) x += w + 16;
        }
        if (n > 1) pill(1000, 664, 256, stack ? Btn::UPDOWN : Btn::LEFTRIGHT, "Choose", false, nullptr);
    }
}

// ---- input

enum Key { K_UP, K_DOWN, K_LEFT, K_RIGHT, K_A, K_B, K_PREV, K_NEXT, K_N };

static void key(Key k) {
    if (Q.open) {                           // focus stays in the question until it is answered
        const int n = (int)Q.items.size();
        if (k == K_LEFT || k == K_UP) Q.focus = (Q.focus + n - 1) % n;
        else if (k == K_RIGHT || k == K_DOWN) Q.focus = (Q.focus + 1) % n;
        else if (k == K_B) close_question();
        else if (k == K_A) { const auto act = Q.items[(size_t)Q.focus].act; act(); }   // a copy: the action may ask something else
        return;
    }
    if (k == K_B) return back();
    if (k == K_PREV || k == K_NEXT) {
        if (screen == SETTINGS) tab(k == K_NEXT ? 1 : -1);
        return;
    }
    if (screen == JOB) {
        if (k == K_UP || k == K_DOWN) log_scroll += k == K_UP ? 3 : -3;
        else if (k == K_A && !J.running) back();
        return;
    }
    const std::vector<Item> it = items();
    const int n = (int)it.size();
    int &f = focus[screen];
    f = std::clamp(f, 0, n - 1);
    if (k == K_UP) f = (f + n - 1) % n;
    else if (k == K_DOWN) f = (f + 1) % n;
    else if (k == K_A) it[(size_t)f].act();
    else if (screen == SETTINGS) change_setting(groups[group_index].rows[(size_t)f], k == K_LEFT ? -1 : 1);
}

static void mouse(float x, float y, bool click) {
    mouse_at = {x, y};
    for (const Hit &h : hits) {
        const ImVec2 a = P(h.x, h.y), b = P(h.x + h.w, h.y + h.h);
        if (x < a.x || y < a.y || x >= b.x || y >= b.y) continue;
        if (h.focus >= 0) (Q.open ? Q.focus : focus[screen]) = h.focus;
        if (click && h.click) {
            const auto c = h.click;
            hits.clear();                   // the action can replace the page before the next mouse event
            c();
        }
        return;
    }
}

static Pad style(SDL_Gamepad *g) {          // the prompts setting of the game, else the pad's own kind
    const std::string p = cfg_value("AC_PROMPTS");
    if (p == "xbox") return XBOX;
    if (p == "playstation") return PLAYSTATION;
    if (p == "nintendo") return NINTENDO;
    switch (SDL_GetGamepadType(g)) {
    case SDL_GAMEPAD_TYPE_PS3: case SDL_GAMEPAD_TYPE_PS4: case SDL_GAMEPAD_TYPE_PS5: return PLAYSTATION;
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO: case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT: case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return NINTENDO;
    default: return XBOX;
    }
}

// The D-pad and the left stick, with repeat; the right stick scrolls the log. A is the button labelled A (or the cross).
static void pads() {
    static Uint64 next[K_N];
    static bool held[K_N], seen;
    bool now[K_N] = {};
    int n = 0;
    float scroll = 0;
    SDL_Gamepad *used = nullptr, *first = nullptr;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; i < n; i++) {
        SDL_Gamepad *g = SDL_GetGamepadFromID(ids[i]);
        if (!g) continue;
        first = first ? first : g;
        auto ax = [&](SDL_GamepadAxis a) { return (float)SDL_GetGamepadAxis(g, a) / 32768; };
        auto bt = [&](SDL_GamepadButton b) { return SDL_GetGamepadButton(g, b); };
        const float x = ax(SDL_GAMEPAD_AXIS_LEFTX), y = ax(SDL_GAMEPAD_AXIS_LEFTY), r = ax(SDL_GAMEPAD_AXIS_RIGHTY);
        const bool swap = SDL_GetGamepadButtonLabel(g, SDL_GAMEPAD_BUTTON_SOUTH) == SDL_GAMEPAD_BUTTON_LABEL_B;   // Nintendo: A on the right
        const bool mine[K_N] = {bt(SDL_GAMEPAD_BUTTON_DPAD_UP) || y < -0.6f, bt(SDL_GAMEPAD_BUTTON_DPAD_DOWN) || y > 0.6f,
                                bt(SDL_GAMEPAD_BUTTON_DPAD_LEFT) || x < -0.6f, bt(SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || x > 0.6f,
                                bt(swap ? SDL_GAMEPAD_BUTTON_EAST : SDL_GAMEPAD_BUTTON_SOUTH),
                                bt(swap ? SDL_GAMEPAD_BUTTON_SOUTH : SDL_GAMEPAD_BUTTON_EAST),
                                bt(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER), bt(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)};
        for (int k = 0; k < K_N; k++)
            if (mine[k]) now[k] = true, used = g;
        if (fabsf(r) > 0.2f) scroll = r, used = g;
    }
    if (used) pad = style(used);
    else if (!seen && first) pad = style(first);   // a pad already there at the start shows its buttons from the first frame
    seen |= first != nullptr;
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
    float x, y;                             // CLICK:x:y and HOVER:x:y, in layout units
    if (sscanf(s.c_str(), "CLICK:%f:%f", &x, &y) == 2) mouse(P(x, y).x, P(x, y).y, true);
    if (sscanf(s.c_str(), "HOVER:%f:%f", &x, &y) == 2) mouse(P(x, y).x, P(x, y).y, false);
    if (s == "KEYS" || s == "XBOX" || s == "PS") pad = s == "KEYS" ? KEYS : s == "XBOX" ? XBOX : PLAYSTATION;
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
            else if (e.type == SDL_EVENT_WINDOW_MOUSE_LEAVE) mouse_at = {-1, -1};
            else if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button == SDL_BUTTON_LEFT)
                pad = KEYS, mouse(e.button.x * den, e.button.y * den, true);
            else if (e.type == SDL_EVENT_MOUSE_WHEEL) pad = KEYS, log_scroll += e.wheel.y * 3;
            else if (e.type == SDL_EVENT_KEY_DOWN) {
                const SDL_Keycode k = e.key.key;
                pad = KEYS;
                if (k == SDLK_UP) key(K_UP);
                else if (k == SDLK_DOWN) key(K_DOWN);
                else if (k == SDLK_LEFT) key(K_LEFT);
                else if (k == SDLK_RIGHT) key(K_RIGHT);
                else if ((k == SDLK_Q || k == SDLK_PAGEUP) && !e.key.repeat) key(K_PREV);
                else if ((k == SDLK_E || k == SDLK_PAGEDOWN) && !e.key.repeat) key(K_NEXT);
                else if (k == SDLK_TAB) key(e.key.mod & SDL_KMOD_SHIFT ? K_UP : K_DOWN);
                else if (!e.key.repeat && (k == SDLK_RETURN || k == SDLK_KP_ENTER || k == SDLK_SPACE)) key(K_A);
                else if (!e.key.repeat && (k == SDLK_ESCAPE || k == SDLK_BACKSPACE)) key(K_B);
            }
        }
        pads();
        int w = 0, h = 0;
        SDL_GetRenderOutputSize(ren, &w, &h);
        if (w < 1 || h < 1 || SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED) { SDL_Delay(50); continue; }
        S = std::min((float)w / W, (float)h / H), OX = ((float)w - W * S) / 2, OY = ((float)h - H * S) / 2;
        LX = -OX / S, RX = ((float)w - OX) / S;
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
