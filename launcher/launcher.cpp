// "TacticBunnies Launcher.exe", in a release "TacticBunnies.exe": installs and starts the game, updates and compiles the build, compiles the shaders and downloads the
// upscaler DLLs. SDL3 for the window and the controller, Dear ImGui's draw lists for the picture. Built by
// tools/dev_build.py into build/mrkb/; the build jobs need the project folder two levels up, the rest only the game. In a
// release it stands at the top of that folder.
//
// Up/down choose (left/right too on the upscaler cards and in a question), A/Enter acts, B/Esc goes one step back. On the
// settings page LB/RB (Q/E) switch the tabs, which the d-pad never reaches, and left/right change the value; the right
// stick scrolls the log and the long lists. The mouse hovers and clicks all of it, the button prompts included. The look is the game's pause
// menu as a poster, in the game's own fonts when tools/dev_build.py could take them from the dump. KB_LAUNCHER_TEST="DOWN,A,WAIT60,DONE,CLICK:x:y,SHOT=x.bmp,QUIT" acts by
// itself, one step every ten frames (docs/building.md).
#include <SDL3/SDL.h>
#include <windows.h>
#include <shlobj.h>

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
#include <utility>
#include <vector>

#include "imgui.h"
extern "C" {
#include "../runtime/cfg.h"
#include "../runtime/platform/platform.h"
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
// The colours of the game's menus: royal blue under lighter stripes, navy cards, a yellow slab, cyan button prompts.
static constexpr ImU32 BLUE = IM_COL32(0, 81, 181, 255), CYAN = IM_COL32(0, 182, 255, 255), NAVY = IM_COL32(11, 31, 92, 255),
                       WHITE = IM_COL32(255, 255, 255, 255), YELLOW = IM_COL32(255, 210, 0, 255), AMBER = IM_COL32(240, 168, 0, 255),
                       DEEP = IM_COL32(6, 42, 120, 255), CARD = IM_COL32(7, 26, 82, 255), STRIP = IM_COL32(6, 26, 78, 255),
                       STRIPE1 = IM_COL32(10, 95, 204, 255), STRIPE2 = IM_COL32(0, 68, 158, 255), PALE = IM_COL32(191, 211, 255, 255),
                       SOFT = IM_COL32(201, 214, 245, 255), MUTED = IM_COL32(166, 187, 234, 255), GREEN = IM_COL32(60, 208, 112, 255),
                       RED = IM_COL32(255, 107, 122, 255);

static SDL_Window *win;
static SDL_Renderer *ren;
static SDL_Texture *font_tex;
static ImFont *f_title, *f_num, *f_huge, *f_menu, *f_head, *f_body, *f_small;   // f_title, f_num, f_huge: the game's logo font
static float S = 1, OX, OY;                 // layout units to pixels
static float made_for;                      // the scale the fonts were made for
static ImDrawList *dl;
static fs::path dir, root;                  // the game's folder; the project folder, empty without one
static bool release;                        // unpacked from a release's zip, not a copy of the repository
static bool managed;                        // started by RecompLauncher, which updates this copy itself
static bool quit;

// ---- jobs: one program at a time, its output in lines

static struct {
    std::mutex m;
    std::deque<std::string> lines;
    std::string title, phase, error;     // error: what the player can do about it ("!! " lines of tools/install.py)
    int done = 0, total = 0;                // of the step
    float from = 0, to = 0, part = 0;       // the share of the whole job before and after the step; to = 0: not known
    std::thread reader;
    HANDLE group = nullptr;                 // a job object: Stop and closing the launcher end every child
    std::atomic<bool> running = false, hold = false;   // hold: files are being replaced, it must not be stopped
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

static void job_step(std::string name, float from, float to, bool hold) {
    J.hold = hold;
    J.phase = std::move(name), J.done = J.total = 0, J.from = from, J.to = to, J.part = std::max(J.part, from);
}

static void job_line(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == ' ')) s.pop_back();
    if (s.empty()) return;
    if (s.rfind("[host] ", 0) == 0) s.erase(0, 7);
    int a, b;
    float from = 0, to = 0;
    std::lock_guard l(J.m);
    if (parse_progress(s.c_str(), &a, &b)) J.done = a, J.total = b;
    if (s.rfind("gfx_shader: prewarm: ", 0) == 0) J.phase = "Translating shaders", J.from = 0, J.to = 0.8f;
    else if (s.rfind("vk_pipeline: library prebuild: ", 0) == 0) J.phase = "Building them in the graphics driver", J.from = 0.8f, J.to = 1;
    else if (s.rfind("vk: using gpu ", 0) == 0) J.title += " for" + s.substr(s.find(':', 4) + 1);
    else if (s.rfind("== ", 0) == 0) {      // a step of tools/install.py or tools/dev_build.py: "== name @from-to"; "!" after it: hold
        const size_t at = s.rfind(" @");
        const bool hold = s.back() == '!';
        if (at != s.npos && sscanf(s.c_str() + at, " @%f-%f", &from, &to) == 2) s.erase(at);
        job_step(s.substr(3), from / 100, to / 100, hold);
    }
    else if (s.rfind("!! ", 0) == 0) J.error = s.substr(3);
    if (J.total) {
        const float share = (float)J.done / (float)J.total;
        J.part = J.to > 0 ? std::max(J.part, J.from + (J.to - J.from) * share) : share;   // the whole never goes back
    }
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

// Runs a program to its end, each line of its output to `line`; returns its exit code
static DWORD capture(const std::wstring &cmd, const fs::path &cwd, HANDLE group, void (*line)(std::string)) {
    SECURITY_ATTRIBUTES sa = {sizeof sa, nullptr, TRUE};
    HANDLE r = nullptr, w = nullptr;
    PROCESS_INFORMATION pi = {};
    DWORD code = 1;
    if (!CreatePipe(&r, &w, &sa, 0)) return code;
    SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
    const bool ok = start(cmd, cwd, w, group, &pi);
    const DWORD err = GetLastError();
    CloseHandle(w);
    if (!ok) line("Could not start the program (Windows error " + std::to_string(err) + ")");
    char buf[4096];
    std::string s;
    for (DWORD n; ok && ReadFile(r, buf, sizeof buf, &n, nullptr) && n;)
        for (DWORD i = 0; i < n; i++)
            if (buf[i] == '\n') line(s), s.clear();
            else s += buf[i];
    line(s);
    CloseHandle(r);
    if (ok) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
    }
    return code;
}

static HANDLE job_object() {                // closing it, as the launcher's end does, ends every program in it
    HANDLE h = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(h, JobObjectExtendedLimitInformation, &li, sizeof li);
    return h;
}

static void job_start(const char *title, const std::wstring &cmd, const fs::path &cwd) {
    if (J.reader.joinable()) J.reader.join();
    if (J.group) CloseHandle(J.group);
    J.group = job_object();
    J.lines.clear(), J.title = title, J.phase = "Starting", J.error.clear(), J.done = J.total = 0, J.from = J.to = J.part = 0, J.stopped = J.hold = false, J.code = 1;
    J.t0 = SDL_GetTicks(), J.running = true;
    J.reader = std::thread([cmd, cwd] {
        J.code = capture(cmd, cwd, J.group, job_line);
        J.t1 = SDL_GetTicks();
        J.running = false;
    });
}

static std::wstring quoted(const fs::path &p) { return L"\"" + p.wstring() + L"\""; }
static std::wstring python(const std::wstring &args) { return quoted(root / "toolchain/python/python.exe") + L" -u " + args; }

// ---- what is there

static std::atomic<ShaderCacheStatus> cache_status{CACHE_PRIMARY};
static bool has_game;
static bool unfinished;                     // an update's files are here, but the game is not compiled with them yet
static int newer;                           // source files newer than what was built from them
static std::string built;

static std::string stamp(fs::file_time_type t) {   // in this PC's time
    const time_t tt = std::chrono::system_clock::to_time_t(
        std::chrono::time_point_cast<std::chrono::system_clock::duration>(fs::file_time_type::clock::to_sys(t)));
    char b[64];
    const tm *l = localtime(&tt);
    return l && strftime(b, sizeof b, "%d %b %Y, %H:%M", l) ? b : "?";
}

static void look() {
    std::error_code ec;
    const fs::path exe = dir / "tacticbunnies.exe";
    has_game = fs::exists(exe, ec);
    newer = 0, built.clear(), unfinished = false;
    char part[5] = {};                      // tools/update.py: "swap" while not all of them are there
    if (FILE *f = root.empty() ? nullptr : _wfopen((root / "build/update.part").c_str(), L"rb")) {
        (void)!fread(part, 1, 4, f), fclose(f);
        unfinished = strcmp(part, "swap") != 0;
    }
    if (!has_game) return;
    const auto t = fs::last_write_time(exe, ec);
    built = stamp(t);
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

// ---- drawing: a poster in the game's colours. Royal blue under tilted stripes, the page title on a tilted yellow slab,
// the chosen thing a white block on a hard yellow shadow, the button prompts on a slanted strip at the bottom

static float LX, RX, TY, BY;                // the window's edges in layout units (wider or taller than 16:9)
static ImVec2 mouse_at = {-1, -1};          // pixels

static ImVec2 P(float x, float y) { return {OX + x * S, OY + y * S}; }
static void box(float x, float y, float w, float h, ImU32 c, float r = 0) { dl->AddRectFilled(P(x, y), P(x + w, y + h), c, r * S); }
static void quad(ImVec2 a, ImVec2 b, ImVec2 c, ImVec2 d, ImU32 col) { dl->AddQuadFilled(P(a.x, a.y), P(b.x, b.y), P(c.x, c.y), P(d.x, d.y), col); }
static void rect(float x, float y, float w, float h, ImU32 c) { quad({x, y}, {x + w, y}, {x + w, y + h}, {x, y + h}, c); }   // smooth when tilted
// A block leaning forward: its top k further right, its bottom k further left
static void slant(float x, float y, float w, float h, float k, ImU32 c) { quad({x + k, y}, {x + w + k, y}, {x + w - k, y + h}, {x - k, y + h}, c); }
static void block(float x, float y, float w, float h, float k, ImU32 c, ImU32 shadow, float d) {
    slant(x + d, y + d, w, h, k, shadow);
    slant(x, y, w, h, k, c);
}
static float px_of(ImFont *f, float px) { return px > 0 ? px * S : f->FontSize; }   // a size in layout units, else the font's own
static void text(ImFont *f, float x, float y, ImU32 c, const std::string &s, float wrap = 0, float px = 0) {
    dl->AddText(f, px_of(f, px), P(x, y), c, s.data(), s.data() + s.size(), wrap * S);
}
static float width(ImFont *f, const std::string &s, float px = 0) { return f->CalcTextSizeA(px_of(f, px), FLT_MAX, 0, s.c_str()).x / S; }
static float mid(ImFont *f, float cy, float px = 0) { return cy - px_of(f, px) / S / 2; }   // the top of a line centred on cy
static std::string up(std::string s) {
    for (size_t i = 0; i < s.size(); i++) {
        const unsigned char c = (unsigned char)s[i];
        if (i && s[i - 1] == '\xc3' && c >= 0xa0 && c <= 0xbe && c != 0xb7) s[i] = (char)(c - 0x20);   // an accented letter of Latin-1
        else s[i] = (char)toupper(c);
    }
    return s;
}
static std::string big(const std::string &s) { return f_title->FindGlyphNoFallback('a') ? s : up(s); }   // capitals only, perhaps
static float fit(ImFont *f, const std::string &s, float px, float room) { return std::min(px, px * room / width(f, s, px)); }
static std::string version() {              // the VERSION file at the project's root, built in
    static const char v[] = {
#embed "../VERSION"
        , 0};
    std::string s = v;
    while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    return s;
}
// Spaced-out capitals, as the game's small labels; returns the width
static float spaced(ImFont *f, float px, float x, float y, ImU32 c, const std::string &s, float track, bool draw = true) {
    float at = x;
    for (size_t i = 0; i < s.size(); i++) {
        const std::string ch(1, s[i]);
        if (draw) text(f, at, y, c, ch, 0, px);
        at += width(f, ch, px) + (i + 1 < s.size() ? px * track : 0);
    }
    return at - x;
}
// Wrapped text with room between its lines (ImGui's own wrap sets them tight); returns the height. draw = false measures.
static float para(ImFont *f, float x, float y, ImU32 c, const std::string &s, float wrap, float px, float lead, bool draw = true) {
    const float size = px_of(f, px);
    float at = y;
    for (size_t i = 0; i <= s.size();) {
        const size_t nl = std::min(s.find('\n', i), s.size());
        const std::string part = s.substr(i, nl - i);
        const char *b = part.c_str(), *end = b + part.size();
        do {                                // a blank paragraph still takes its line
            const char *e = f->CalcWordWrapPositionA(size / f->FontSize, b, end, wrap * S);
            if (e == b && e < end) e++;
            if (draw) text(f, x, at, c, std::string(b, e), 0, px);
            at += size / S * lead;
            for (b = e; b < end && *b == ' '; b++) {}
        } while (b < end);
        i = nl + 1;
    }
    return at - y;
}
static bool over(float x, float y, float w, float h) {
    const ImVec2 a = P(x, y), b = P(x + w, y + h);
    return mouse_at.x >= a.x && mouse_at.y >= a.y && mouse_at.x < b.x && mouse_at.y < b.y;
}

// What the mouse reaches this frame: hovering moves the focus to `focus` (-1: none), a click runs `click`. Things drawn
// tilted keep their turn, so that the mouse is turned back before the test.
struct Hit { float x, y, w, h; int focus; std::function<void()> click; float deg, px, py; };
static std::vector<Hit> hits;
static float hit_deg, hit_px, hit_py;
static void hit(float x, float y, float w, float h, int focus, std::function<void()> click) {
    hits.push_back({x, y, w, h, focus, std::move(click), hit_deg, hit_px, hit_py});
}

static void fonts() {
    if (made_for == S) return;
    made_for = S;
    ImFontAtlas *a = ImGui::GetIO().Fonts;
    a->Clear();
    wchar_t wd[MAX_PATH];
    GetWindowsDirectoryW(wd, MAX_PATH);
    // The game's own fonts, which tools/dev_build.py takes from the player's dump; else Windows' fonts, else Roboto.
    auto load = [&](const char *game, const char *windows, float size, const ImWchar *ranges = nullptr) {
        std::error_code ec;
        for (const fs::path &p : {dir / "fonts" / game, fs::path(wd) / "Fonts" / windows})
            if (fs::exists(p, ec))
                if (ImFont *f = a->AddFontFromFileTTF((const char *)p.u8string().c_str(), size * S, nullptr, ranges)) return f;
        ImFontConfig c;
        c.FontDataOwnedByAtlas = false;
        return a->AddFontFromMemoryTTF((void *)roboto, sizeof roboto, size * S, &c, ranges);
    };
    static const ImWchar figures[] = {0x20, 0x20, 0x25, 0x25, 0x30, 0x3A, 0};   // the big progress: digits, % and :
    const char *mario = "mario font v3 solid.otf", *bold = "ubigametexttmp3-bold.otf";   // "Ubi Game Text", the menus' font
    f_title = load(mario, "seguibl.ttf", 92), f_num = load(mario, "seguibl.ttf", 34), f_huge = load(mario, "seguibl.ttf", 168, figures);
    static const ImWchar letters[] = {0x20, 0xFF, 0x400, 0x45F, 0};   // the game's languages are listed under their own names
    static const ImWchar chinese[] = {0x4E2D, 0x4E2D, 0x4F53, 0x4F53, 0x6587, 0x6587, 0x7B80, 0x7B80, 0x7E41, 0x7E41, 0x9AD4, 0x9AD4, 0};
    f_menu = load(bold, "seguibl.ttf", 36), f_head = load(bold, "seguisb.ttf", 20, letters);
    ImFontConfig more;
    more.MergeMode = true;
    std::error_code none;
    if (const fs::path yahei = fs::path(wd) / "Fonts/msyh.ttc"; fs::exists(yahei, none))
        a->AddFontFromFileTTF((const char *)yahei.u8string().c_str(), 20 * S, &more, chinese);
    f_body = load("ubigametexttmp3.otf", "segoeui.ttf", 19), f_small = load(bold, "seguisb.ttf", 15);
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
static void shear(int from, float k, float cy) {   // leans what was drawn since `from` forward around the line cy: italics
    const float y0 = OY + cy * S;
    for (int i = from; i < dl->VtxBuffer.Size; i++) dl->VtxBuffer[i].pos.x += (y0 - dl->VtxBuffer[i].pos.y) * k;
}

// The triangle beside a value that can change; smaller ones in the key prompts.
static void arrow(float x, float cy, int dir, ImU32 col = YELLOW, float k = 1) {
    const float d = (float)dir * k;
    const ImVec2 a = P(x - 9 * d, cy - 13 * k), b = P(x + 11 * d, cy), c = P(x - 9 * d, cy + 13 * k);
    if (dir > 0) dl->AddTriangleFilled(a, b, c, col);
    else dl->AddTriangleFilled(c, b, a, col);   // clockwise either way, for the anti-aliased edge
}

// The page title on a yellow slab that runs off the top left, turned by deg around (x0, y0); its far end breaks into
// squares like the bands of the game's menus.
struct Square { float x, y, s, a; };
static void slab(float x0, float y0, float w, float h, float deg, float drop, const std::string &name, float size, float tx, float ty,
                 std::initializer_list<Square> squares) {
    const int from = dl->VtxBuffer.Size;
    rect(x0 - 600, y0 - 600 + drop, w + 600, h + 600, DEEP);
    rect(x0 - 600, y0 - 600, w + 600, h + 600, YELLOW);
    for (const Square &q : squares) rect(x0 + q.x, y0 + q.y, q.s, q.s, IM_COL32(255, 210, 0, (int)(255 * q.a)));
    const std::string t = big(name);
    size = fit(f_title, t, size, w - tx - 40);   // a long title gets smaller, never off the slab
    text(f_title, x0 + tx + size / 17, y0 + ty + size / 17, AMBER, t, 0, size);
    text(f_title, x0 + tx, y0 + ty, NAVY, t, 0, size);
    tilt(from, deg, P(x0, y0));
}
static void page_slab(const std::string &name) {
    slab(-120, 0, 700, 150, -4, 12, name, 68, 160, 56, {{712, 62, 18, 1}, {736, 96, 14, .75f}, {710, 122, 18, .85f}, {758, 72, 10, .45f}});
}
static void sticker(float x, float y, float deg, const std::string &s) {   // a white label stuck on at an angle
    const int from = dl->VtxBuffer.Size;
    const float w = spaced(f_small, 13, 0, 0, 0, s, 0.12f, false) + 24;
    rect(x + 4, y + 4, w, 30, DEEP), rect(x, y, w, 30, WHITE);
    spaced(f_small, 13, x + 12, mid(f_small, y + 15, 13), NAVY, s, 0.12f);
    tilt(from, deg, P(x + w / 2, y + 15));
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
        const ImU32 dim = IM_COL32(0, 182, 255, 80);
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

// A button prompt: its button, then what it does in spaced capitals. With `click` the mouse can use it too (it turns
// yellow under the pointer). Returns the width.
static float prompt(float x, float cy, Btn b, const std::string &label, const std::function<void()> &click, bool draw = true) {
    const std::string s = up(label);
    const float gw = glyph(0, 0, b, false), w = gw + 10 + spaced(f_small, 15, 0, 0, 0, s, 0.1f, false);
    if (!draw) return w;
    glyph(x, cy, b);
    spaced(f_small, 15, x + gw + 10, mid(f_small, cy, 15), click && over(x, cy - 18, w, 36) ? YELLOW : WHITE, s, 0.1f);
    if (click) hit(x, cy - 18, w, 36, -1, click);
    return w;
}
struct Prompt { Btn b; const char *label; std::function<void()> click; };
static void prompts(std::initializer_list<Prompt> left, std::initializer_list<Prompt> right) {
    auto edge = [](float x) { return 671.6f - 29.6f * x / W; };   // the strip's top rises to the right
    quad({LX, edge(LX)}, {RX, edge(RX)}, {RX, BY}, {LX, BY}, STRIP);
    float x = LX + 44, w = 0;
    for (const Prompt &p : left) x += prompt(x, 689, p.b, p.label, p.click) + 28;
    for (const Prompt &p : right) w += prompt(0, 0, p.b, p.label, p.click, false) + 28;
    x = RX - 44 - w + 28;
    for (const Prompt &p : right) x += prompt(x, 689, p.b, p.label, p.click) + 28;
}

// ---- screens

struct Item { std::string label; std::function<void()> act; int info = 0; };   // info: the text of the home page's card
enum Screen { HOME, FILES, JOB, SETTINGS, INSTALL, BROWSE, SAVES, SCREEN_COUNT };
static Screen screen = HOME;
static int focus[SCREEN_COUNT];
static float log_scroll;                    // lines up from the end

static void background(float ww, float wh) {
    dl->AddRectFilled({0, 0}, {ww, wh}, BLUE);
    const int from = dl->VtxBuffer.Size;    // the tilted stripes of the game's pause menu
    const float l = LX - 500, w = RX - LX + 1000;
    rect(l, 150, w, 150, STRIPE1), rect(l, 318, w, 18, IM_COL32(0, 182, 255, 90)), rect(l, 520, w, 110, STRIPE2);
    tilt(from, -10, P(650, 360));
    for (float y = TY - 36; y < TY + 400; y += 16)     // halftone dots, fading out of the top right corner
        for (float x = RX + 34; x > RX - 600; x -= 16) {
            const float t = hypotf((RX + 40 - x) / 640, (y - TY + 40) / 440) / 1.414f, a = std::clamp((0.7f - t) / 0.6f, 0.f, 1.f);
            if (a > 0) dl->AddCircleFilled(P(x, y), 2.2f * S, IM_COL32(255, 255, 255, (int)(43 * a)), 6);
        }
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
    while (J.running && J.hold) SDL_Delay(20);   // a few seconds: half replaced files are of no use
    J.stopped = J.running;
    TerminateJobObject(J.group, 1);
    close_question();
}
static void ask_quit() {
    if (!J.running) { quit = true; return; }
    ask("Stop and quit?", "Work is still running. What is finished so far is kept.",
        {{"Keep going", close_question}, {"Stop and quit", [] { stop_job(), quit = true; }}});
}
static bool missing_upscaler();
static void no_game() {
    ask("No game here yet", "tacticbunnies.exe is not next to this launcher. Choose \"Install game\" first.", {{"OK", close_question}});
}
static void start_game(const wchar_t *arg, bool asked = false) {
    PROCESS_INFORMATION pi;
    if (!has_game) return no_game();
    if (!asked && missing_upscaler()) return;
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

// ---- the installation: the player's game, then tools/install.py

static struct { bool packages = false; fs::path folder, game, update, keys; } G;
static void (*after)();                     // when the job has ended
static struct {                             // the file list; it does without Windows' dialog, which no controller reaches
    fs::path at;                            // empty: the drives
    fs::path *into = nullptr;
    bool folder = false;
    Screen back = INSTALL;                  // the page that asked
    std::vector<fs::path> dirs, files;
} L;

static std::string utf8(const fs::path &p) {
    const auto s = p.u8string();
    return {s.begin(), s.end()};
}
static std::wstring argument(const fs::path &p) {   // a last backslash would take the quote with it
    const std::wstring s = p.wstring();
    return L"\"" + s + (s.ends_with(L'\\') ? L"\\\"" : L"\"");
}

static void list_folder(const fs::path &p) {
    L.at = p, L.dirs.clear(), L.files.clear(), focus[BROWSE] = 0, log_scroll = 0;
    if (p.empty()) {
        for (int i = 0; i < 26; i++)
            if (GetLogicalDrives() >> i & 1) L.dirs.push_back(std::wstring(1, (wchar_t)(L'A' + i)) + L":\\");
        return;
    }
    std::error_code ec, e2;
    for (fs::directory_iterator it(p, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        const DWORD a = GetFileAttributesW(it->path().c_str());
        if (a == INVALID_FILE_ATTRIBUTES || a & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;
        std::wstring x = it->path().extension().wstring();
        for (wchar_t &c : x) c = (wchar_t)towlower(c);
        if (it->is_directory(e2)) L.dirs.push_back(it->path());
        else if (!L.folder && (L.into == &G.keys ? x == L".keys" : x == L".xci" || x == L".nsp")) L.files.push_back(it->path());
    }
    auto by_name = [](const fs::path &a, const fs::path &b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; };
    std::sort(L.dirs.begin(), L.dirs.end(), by_name), std::sort(L.files.begin(), L.files.end(), by_name);
}
static void browse(fs::path *into, bool folder) {
    std::error_code ec;
    fs::path from = !into->empty() ? *into : !G.game.empty() ? G.game : G.folder;   // where the last choice was
    if (!from.empty()) from = from.parent_path();
    L.into = into, L.folder = folder, L.back = screen;
    list_folder(fs::is_directory(from, ec) ? from : fs::path());
    screen = BROWSE;
}
static void ask_import();
static void choose(const fs::path &p) {
    std::error_code ec;
    *L.into = p;
    if (L.back == SAVES) return screen = SAVES, ask_import();
    if (G.keys.empty() && L.into == &G.game && fs::exists(p.parent_path() / "prod.keys", ec)) G.keys = p.parent_path() / "prod.keys";
    screen = INSTALL;
}
static void open_install() {
    std::error_code ec;
    const wchar_t *home = _wgetenv(L"USERPROFILE");
    if (G.keys.empty() && home && fs::exists(fs::path(home) / ".switch/prod.keys", ec)) G.keys = fs::path(home) / ".switch/prod.keys";
    close_question(), screen = INSTALL, focus[INSTALL] = 0;
}
static void installed();
static void install(const std::wstring &args) {
    run("Installation", python(L"tools/install.py" + args), root);
    after = installed;
}
static void begin_install() {
    if (G.packages ? G.game.empty() || G.keys.empty() : G.folder.empty())
        return ask("Something is missing", G.packages ? "Choose the game file and prod.keys first." : "Choose the game folder first.",
                   {{"OK", close_question}});
    std::wstring args = L" --folder " + argument(G.folder);
    if (G.packages) {
        args = L" --game " + argument(G.game) + L" --keys " + argument(G.keys);
        if (!G.update.empty()) args += L" --update " + argument(G.update);
    }
    ask("Start the installation?", "It takes 15 to 25 minutes and uses the processor fully: keep the PC plugged in. It can be stopped and "
        "continued. Your game files are only read.", {{"Start", [args] { install(args); }}, {"Cancel", close_question}});
}
static void desktop_shortcut() {
    wchar_t me[4096], desk[MAX_PATH];
    IShellLinkW *l = nullptr;
    IPersistFile *f = nullptr;
    bool ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) &&
              SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, desk)) &&
              SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void **)&l));
    if (ok) {
        GetModuleFileNameW(nullptr, me, 4096);
        l->SetPath(me), l->SetWorkingDirectory(fs::path(me).parent_path().c_str());
        ok = SUCCEEDED(l->QueryInterface(IID_IPersistFile, (void **)&f)) &&
             SUCCEEDED(f->Save((fs::path(desk) / "TacticBunnies.lnk").c_str(), TRUE));
    }
    if (f) f->Release();
    if (l) l->Release();
    ask(ok ? "Shortcut made" : "No shortcut", ok ? "TacticBunnies is on your desktop now." : "Windows did not allow making the shortcut.",
        {{"OK", close_question}});
}
static void installed() {                   // the installation ended, one way or the other
    look();
    if (J.code) {
        if (!J.stopped && !J.error.empty()) ask("The installation stopped", J.error, {{"Choose again", open_install}, {"Close", close_question}});
        return;
    }
    made_for = 0, screen = HOME, focus[HOME] = 0;   // the game's own fonts are there now
    ask("The game is ready", "Its shaders are prepared for the graphics card in use. After a change of graphics card or driver, choose \"Compile shaders\". NVIDIA DLSS, Intel XeSS and AMD FSR 4 are "
        "optional downloads under \"Upscaler files\".",
        {{"Play", [] { start_game(L""); }}, {"Desktop shortcut", desktop_shortcut}, {"Close", close_question}});
}

// ---- saves. The profile folder and the game's own steps to replace a save are in runtime/fs_host.c: save/<owner> is the
// committed save, a save-tx/ready-<n> beside it is newer, save-backup has the last three the game replaced. The launcher
// adds backups/. A save is a folder with "user" in it.

struct Save { fs::path at; bool automatic; fs::file_time_type time; uintmax_t size; };
static struct { Save now; bool any = false; std::vector<Save> kept; } V;
static fs::path import_from;

static fs::path profile() {                 // as runtime/main.c finds it; the game moves the old folder, the launcher only uses it
    std::error_code ec;
    if (const char *p = cfg_get("TB_PROFILE_DIR"); p && *p) return dir / fs::path(reinterpret_cast<const char8_t *>(p));
    const fs::path top = dir.parent_path().parent_path(), old = top / "build/profile-mrkb";
    if (fs::is_directory(dir / "profile", ec)) return dir / "profile";
    return !fs::is_directory(top / "saves", ec) && fs::is_directory(old, ec) ? old : top / "saves";
}
static fs::path owner(const fs::path &prof) {   // the committed save's folder, named after the game's local account
    unsigned long long id[2];
    FILE *f = _wfopen((prof / "account.uid").c_str(), L"rb");
    const bool ok = f && fread(id, sizeof id, 1, f) == 1;
    if (f) fclose(f);
    char name[40];
    snprintf(name, sizeof name, "%016llx%016llx", id[1], id[0]);
    return ok ? prof / "save" / name : fs::path();
}
static bool is_save(const fs::path &user) { std::error_code ec; return fs::is_regular_file(user / "RKB_Profile.SAVE", ec); }
static std::vector<std::pair<unsigned, fs::path>> ready(const fs::path &prof) {   // the newest first
    std::vector<std::pair<unsigned, fs::path>> r;
    std::error_code ec;
    for (fs::directory_iterator it(prof / "save-tx", ec), end; !ec && it != end; it.increment(ec)) {
        unsigned n;
        wchar_t more;
        if (swscanf(it->path().filename().c_str(), L"ready-%u%c", &n, &more) == 1) r.push_back({n, it->path()});
    }
    std::sort(r.rbegin(), r.rend());
    return r;
}
static fs::path newest(const fs::path &prof) {   // what the game would load; empty: nothing yet
    const auto r = ready(prof);
    const fs::path p = r.empty() ? owner(prof) : r[0].second;
    return !p.empty() && is_save(p / "user") ? p : fs::path();
}
static Save measure(const fs::path &user, bool automatic) {
    Save s = {user.parent_path(), automatic, fs::file_time_type::min(), 0};
    std::error_code ec, e2;
    for (fs::directory_iterator it(user, ec), end; !ec && it != end; it.increment(ec))
        s.time = std::max(s.time, it->last_write_time(e2)), s.size += it->file_size(e2);
    return s;
}
static void list_saves() {
    const fs::path prof = profile(), p = newest(prof);
    V.any = !p.empty(), V.kept.clear();
    if (V.any) V.now = measure(p / "user", false);
    std::error_code ec;
    for (const char *d : {"backups", "save-backup"})
        for (fs::directory_iterator it(prof / d, ec), end; !ec && it != end; it.increment(ec))
            if (is_save(it->path() / "user")) V.kept.push_back(measure(it->path() / "user", *d == 's'));
    std::sort(V.kept.begin(), V.kept.end(), [](const Save &a, const Save &b) { return a.time > b.time; });
}
static fs::path new_backup(const fs::path &prof) {   // a name nothing has yet
    char b[64];
    const time_t t = time(nullptr);
    strftime(b, sizeof b, "%Y-%m-%d %H.%M.%S", localtime(&t));
    std::error_code ec;
    fs::create_directories(prof / "backups", ec);
    fs::path p = prof / "backups" / b;
    for (int i = 2; fs::exists(p, ec); i++) p = prof / "backups" / (std::string(b) + " (" + std::to_string(i) + ")");
    return p;
}
// Copies a save's files to `to`/user. Beside other things (a folder of the player's choice) only the *.SAVE files.
static bool copy_save(const fs::path &user, const fs::path &to) {
    std::error_code ec, e2;
    fs::remove_all(to, e2);
    fs::create_directories(to / "user", ec);
    for (fs::directory_iterator it(user, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file(e2) && (user.filename() == "user" || it->path().extension() == ".SAVE")) {
            const fs::path copy = to / "user" / it->path().filename();
            if (!fs::copy_file(it->path(), copy, ec)) break;
            fs::last_write_time(copy, it->last_write_time(e2), e2);   // the list shows when the game saved
        }
    if (!ec && is_save(to / "user")) return true;
    fs::remove_all(to, e2);
    return false;
}
// A copy of a save becomes a backup under its final name only when it is whole.
static bool back_up(const Save &s) {
    const fs::path prof = profile(), part = prof / "save-tx/launcher.part";
    std::error_code ec;
    if (!copy_save(s.at / "user", part)) return false;
    fs::rename(part, new_backup(prof), ec);
    return !ec;
}
// Moves the game's save to backups/, all of it: a finished commit that waits, the committed save, one on its way out.
static bool put_away(const fs::path &prof, const fs::path &except = {}) {
    std::vector<fs::path> all = {prof / "save-tx/old", owner(prof)};
    for (const auto &r : ready(prof)) all.push_back(r.second);
    std::error_code ec, e2;
    fs::remove_all(prof / "save-tx/new", e2);   // an unfinished commit, which the game throws away too
    for (const fs::path &p : all)
        if (p != except && is_save(p / "user")) {
            fs::rename(p, new_backup(prof), ec);
            if (ec) return false;
        }
    return true;
}
// The game's own order: the copy becomes a finished commit first, so whatever stops this, the game finds a whole save.
static bool replace_save(const fs::path &user) {
    const fs::path prof = profile(), part = prof / "save-tx/launcher.part";
    if (!copy_save(user, part)) return false;
    const auto r = ready(prof);
    const fs::path next = prof / "save-tx" / ("ready-" + std::to_string(r.empty() ? 1 : r[0].first + 1)), to = owner(prof);
    std::error_code ec;
    fs::rename(part, next, ec);
    if (ec) return false;
    if (put_away(prof, next) && !to.empty()) {   // else the game does it at its next start
        fs::create_directories(to.parent_path(), ec);
        fs::remove(to, ec);                 // the empty folder of a game that was never saved
        fs::rename(next, to, ec);
    }
    return true;
}
// A save the player's folder holds: the files themselves, "user", a profile, or a TacticBunnies folder.
static fs::path save_in(const fs::path &p) {
    for (const fs::path &u : {p, p / "user"})
        if (is_save(u)) return u;
    for (const fs::path &prof : {p, p / "saves", p / "build/profile-mrkb"})
        if (const fs::path n = newest(prof); !n.empty()) return n / "user";
    return {};
}
static bool game_runs() {                   // a program that runs cannot be opened for writing
    const HANDLE f = CreateFileW((dir / "tacticbunnies.exe").c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    const bool busy = f == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION;
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    if (busy) ask("The game is running", "Close it first: it would write its own save over this one.", {{"OK", close_question}});
    return busy;
}
static void saves_done(bool ok, const char *title, const char *body) {
    list_saves(), focus[SAVES] = 0;
    if (ok) ask(title, body, {{"OK", close_question}});
    else ask("That did not work", "Check the free space and that no other program has the save files open. No save was deleted.", {{"OK", close_question}});
}
static void ask_current() {
    if (!V.any) return ask("No save yet", "The game makes one when you start playing. A save from another folder can be imported.", {{"OK", close_question}});
    ask("Current save", "Last played on " + stamp(V.now.time) + ".",
        {{"Back up", [] { saves_done(back_up(V.now), "Backup made", "It is in the list and stays there until you delete it."); }},
         {"Delete", [] {
              if (!game_runs()) ask("Start from the beginning?", "The game begins with a new save the next time. The current one moves to your backups, "
                  "where you can restore it or delete it for good.",
                  {{"Cancel", close_question}, {"Move to backups", [] {
                       saves_done(put_away(profile()), "The save is with your backups", "The game begins with a new save the next time.");
                   }}});
          }},
         {"Cancel", close_question}});
}
static void ask_kept(const Save &s) {
    ask(s.automatic ? "Automatic backup" : "Backup", "Saved on " + stamp(s.time) + ".",
        {{"Restore", [s] {
              if (!game_runs()) saves_done(replace_save(s.at / "user"), "Save restored", "The game continues with it the next time. The save that was "
                                           "in use before is kept as a backup.");
          }},
         {"Delete", [s] {
              ask("Delete this backup?", "The save of " + stamp(s.time) + " is deleted for good.", {{"Cancel", close_question}, {"Delete", [s] {
                  std::error_code ec;
                  fs::remove_all(s.at, ec);
                  const int f = focus[SAVES];   // the next one of the list, not back to the top
                  if (ec) saves_done(false, "", "");
                  else list_saves(), close_question(), focus[SAVES] = f;
              }}});
          }},
         {"Cancel", close_question}});
}
static void ask_import() {
    const fs::path user = save_in(import_from);
    if (user.empty()) return ask("No save in this folder", "Choose a folder that holds RKB_Profile.SAVE, or the folder of another TacticBunnies.", {{"OK", close_question}});
    ask("Import this save?", "Saved on " + stamp(measure(user, false).time) + ". The game continues with a copy of it. Your current save, if "
        "there is one, is kept as a backup.",
        {{"Import", [user] { if (!game_runs()) saves_done(replace_save(user), "Save imported", "The game continues with it the next time."); }},
         {"Cancel", close_question}});
}
static void open_saves() { list_saves(), screen = SAVES, focus[SAVES] = 0; }

// ---- updates: tools/update.py asks GitHub and does the work; nothing is downloaded before the player agrees

enum class Up { IDLE, CHECKING, CURRENT, FOUND, FAILED };
static struct {
    std::mutex m;
    std::thread t;
    HANDLE group = nullptr;
    std::atomic<Up> state = Up::IDLE;
    std::string version, page, error, notes;
    int mb = 0;
} U;

static void update_line(std::string s) {
    while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    std::lock_guard l(U.m);
    if (s.rfind("version ", 0) == 0) U.version = s.substr(8);
    else if (s.rfind("size ", 0) == 0) U.mb = (int)(atoll(s.c_str() + 5) >> 20);
    else if (s.rfind("page ", 0) == 0) U.page = s.substr(5);
    else if (s.rfind("note ", 0) == 0) U.notes += "\n- " + s.substr(5);
    else if (s.rfind("!! ", 0) == 0) U.error = s.substr(3);
}
static void check_updates() {
    if (U.state == Up::CHECKING) return;
    if (U.t.joinable()) U.t.join();
    if (!U.group) U.group = job_object();
    U.version.clear(), U.page.clear(), U.error.clear(), U.notes.clear();
    U.state = Up::CHECKING;
    U.t = std::thread([cmd = python(L"tools/update.py check")] {
        const DWORD code = capture(cmd, root, U.group, update_line);
        U.state = code ? Up::FAILED : U.version.empty() ? Up::CURRENT : Up::FOUND;
    });
}
static void restart() {
    PROCESS_INFORMATION pi;
    SetEnvironmentVariableW(L"KB_LAUNCHER_TEST", nullptr);   // a test's keys are for this run
    if (!start(quoted(root / "TacticBunnies.exe"), root, nullptr, nullptr, &pi))
        return ask("The launcher did not start", "Close it and open TacticBunnies.exe again.", {{"OK", close_question}});
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hProcess);
    quit = true;
}
static void start_update();
static void updated() {                     // the update ended, one way or the other
    look();
    if (J.code) {
        if (J.stopped) return;
        if (!J.error.empty()) ask("The update stopped", J.error, {{"Try again", start_update}, {"Close", close_question}});
        else if (unfinished) ask("The update is not finished", "The new files are in place, but the game could not be compiled with them. "
                                 "The log says why. \"Finish update\" on the main page tries again.", {{"OK", close_question}});
        return;
    }
    U.state = Up::CURRENT, screen = HOME, focus[HOME] = 0;
    ask("The update is ready", "The launcher has to start again to use the new version. Your saves, settings and game data are as they were.",
        {{"Restart", restart}, {"Later", close_question}});
}
static void finish_update() { run("Update", python(L"tools/dev_build.py --progress"), root), after = updated; }
static void start_update() { run("Update", python(L"tools/update.py install"), root), after = updated; }
static void ask_update() {
    if (unfinished) return finish_update();
    ask(("Update to " + U.version + "?").c_str(), "This downloads " + std::to_string(U.mb) + " MB and replaces the program files." +
        (has_game ? " Then the game is compiled again where it changed, which can take up to 25 minutes: keep the PC plugged in." : "") +
        " Your saves, settings and game data are not touched.",
        {{"Update", start_update},
         {"What's new", [] { SDL_OpenURL(U.page.c_str()); }}, {"Later", close_question}});
}
static std::string update_info() {
    if (unfinished) return "The files of the new version are in place, but the game has not been compiled with them yet.\n\nThis can take up to "
                           "25 minutes. It can be stopped and continued.";
    std::lock_guard l(U.m);
    switch (U.state) {
    case Up::CHECKING: return "Asking GitHub for the newest version...";
    case Up::CURRENT: return "You have the newest version.\n\nSelect this to ask GitHub again.";
    case Up::FAILED: return (U.error.empty() ? "The check did not work." : U.error) + "\n\nSelect this to try again.";
    case Up::FOUND: return "A new version is available: " + std::to_string(U.mb) + " MB to download." + (U.notes.empty() ? "" : "\n" + U.notes);
    default: return "Ask GitHub whether there is a newer version. Nothing is downloaded before you agree.";
    }
}

// The upscaler of the settings whose files are not here: the game then runs without one.
static const Vendor *missing(const std::string &value) {
    const Vendor *v = value == "dlss" ? &vendors[0] : value == "xess" ? &vendors[1] : value == "fsr4" ? &vendors[2] : nullptr;
    return v && !there(*v) ? v : nullptr;
}
static bool missing_upscaler() {
    const Vendor *v = missing(cfg_value("TB_UPSCALING"));
    if (!v) return false;
    ask((std::string(v->name) + " is not installed").c_str(), std::string(v->name) + " is chosen in the settings, but its files have not "
        "been downloaded. The game would start without an upscaler.",
        {{"Download", [v] { screen = FILES, focus[FILES] = (int)(v - vendors); close_question(); ask_vendor(*v); }},
         {"Play without it", [] { start_game(L"", true); }}, {"Cancel", close_question}});
    return true;
}

// ---- settings: the rows of the game's own menu, asked of the game itself (tacticbunnies.exe --settings, runtime/ui/menu.cpp
// menu_serve), which also changes them, so that there is one list; and the launcher's own two rows

struct Setting { std::string key, name, value, note; bool off; };
struct SettingsGroup { std::string name; std::vector<Setting> rows; };
static std::vector<SettingsGroup> groups;   // the last one is the launcher's
static int group_index;
static struct { std::thread t; std::atomic<bool> done = true; PlatChild *game = nullptr; std::string answer; } R;

// Asks (step 0) or changes a row; the answer without its zero, empty when the game does not answer.
static std::string ask_game(int page, int row, int step, bool held) {
    char line[64], b[4096];
    const int n = snprintf(line, sizeof line, "%d %d %d %d\n", page, row, step, held);
    std::string r;
    if (!R.game || !plat_child_write(R.game, line, (size_t)n)) return r;
    for (long got; r.empty() || r.back();) {
        if ((got = plat_child_read(R.game, b, sizeof b)) <= 0) return "";
        r.append(b, (size_t)got);
    }
    r.pop_back();
    return r;
}

static std::vector<std::string> split(const std::string &s, char end) {   // each part ends with one
    std::vector<std::string> r;
    for (size_t i = 0, e; (e = s.find(end, i)) != s.npos; i = e + 1) r.push_back(s.substr(i, e - i));
    return r;
}

static void show_settings(const std::string &answer) {
    groups.clear();
    for (const std::string &page : split(answer.empty() ? "" : answer.substr(1), 0x1d)) {
        SettingsGroup g;
        for (const std::string &row : split(page, 0x1e)) {
            std::vector<std::string> v = split(row, 0x1f);
            if (g.name.empty()) { g.name = v[0]; continue; }
            if (v.size() < 5) continue;
            std::erase(v[3], '\r');
            while (!v[3].empty() && v[3].back() == '\n') v[3].pop_back();
            for (size_t at; (at = v[3].find("\n\n\n")) != v[3].npos;) v[3].erase(at, 1);
            g.rows.push_back({v[0], v[1], v[2], v[3], v[4] == "1"});
        }
        groups.push_back(std::move(g));
    }
    auto own = [](const char *key, const char *name, const char *note) {
        return Setting{key, name, cfg_bool(key) ? "On" : "Off", managed && !strcmp(key, "TB_UPDATE_CHECK") ? "RecompLauncher updates this copy."
                       : cfg_from_env(key) ? "This value is set by an environment variable and cannot be changed here." : note, cfg_from_env(key) != 0};
    };
    groups.push_back({"Launcher", {
        own("TB_SKIP_INTRO", "Skip intro", "Leaves out the health warning and the Ubisoft and Snowdrop logos at the start of the game. Loading, the title screen and the story scenes stay as they are."),
        own("TB_UPDATE_CHECK", "Check for updates", "The launcher asks GitHub for a newer version when it opens. Nothing is downloaded before you agree.")}});
    group_index = std::min(group_index, (int)groups.size() - 1);
    if (!answer.empty() && answer[0] == '0')
        ask("Settings could not be saved", "Check write access to tacticbunnies.ini in the game's folder.", {{"OK", close_question}});
}

static void open_settings() {
    group_index = focus[SETTINGS] = 0, screen = SETTINGS;
    if (R.t.joinable()) return;             // left and opened again before the game answered
    cfg_init(), groups.clear();
    R.done = false;
    R.t = std::thread([] {
        R.game = plat_child_start((const char *)(dir / "tacticbunnies.exe").u8string().c_str(), "--settings", nullptr);
        R.answer = ask_game(0, 0, 0, false), R.done = true;
    });
}

// Every frame: the first answer comes in; the game's program ends with the page, since a build has to replace its file.
static void settings_tick() {
    if (R.t.joinable() && R.done) R.t.join(), show_settings(R.answer);
    if (R.game && R.done && !R.t.joinable() && screen != SETTINGS) plat_child_stop(R.game), R.game = nullptr, cfg_init();
}

static void change_setting(int row, int step) {   // step: -1, 1, or 2 for the next one and round again
    static Uint64 since, last;              // a held key: long ranges go faster after a second
    const Uint64 now = SDL_GetTicks();
    if (now - last > 250) since = now;
    last = now;
    if (group_index >= (int)groups.size() || groups[(size_t)group_index].rows[(size_t)row].off) return;
    const std::string key = groups[(size_t)group_index].rows[(size_t)row].key;
    std::string answer;
    if (group_index + 1 < (int)groups.size()) answer = ask_game(group_index, row, step, now - since > 1000);
    else {
        cfg_init();                         // the game has written the file since
        cfg_set(key.c_str(), cfg_bool(key.c_str()) ? "0" : "1");
        const bool saved = cfg_save();
        if (!saved) cfg_init();             // show the on-disk value again
        answer = ask_game(0, 0, 0, false);
        if (!saved && !answer.empty()) answer[0] = '0';
    }
    show_settings(answer);
}

// What up/down move through on each page. The settings tabs are not in it: LB/RB (Q/E, the mouse) switch them.
static std::vector<Item> items() {
    if (screen == SETTINGS) {
        std::vector<Item> r;
        if (!groups.empty())
            for (int i = 0; i < (int)groups[(size_t)group_index].rows.size(); i++) r.push_back({"", [i] { change_setting(i, 2); }});
        return r;
    }
    if (screen == FILES) {
        std::vector<Item> r;
        for (const Vendor &v : vendors) r.push_back({v.name, [&v] { ask_vendor(v); }});
        return r;
    }
    if (screen == JOB) return {};
    if (screen == INSTALL) {
        std::vector<Item> r = {{"Source", [] { G.packages = !G.packages; }}};
        if (!G.packages) r.push_back({"Game folder", [] { browse(&G.folder, true); }});
        else r.insert(r.end(), {{"Game file", [] { browse(&G.game, false); }}, {"Update file", [] { browse(&G.update, false); }},
                                {"prod.keys", [] { browse(&G.keys, false); }}});
        r.push_back({"Install", begin_install});
        return r;
    }
    if (screen == BROWSE) {
        std::vector<Item> r;
        if (L.folder && !L.at.empty()) r.push_back({"Use this folder", [p = L.at] { choose(p); }});
        if (!L.at.empty()) r.push_back({"One folder up", [p = L.at] { list_folder(p == p.parent_path() ? fs::path() : p.parent_path()); }});
        for (const fs::path &p : L.dirs) r.push_back({utf8(p.has_filename() ? p.filename() : p), [p] { list_folder(p); }});
        for (const fs::path &p : L.files) r.push_back({utf8(p.filename()), [p] { choose(p); }});
        if (r.empty()) r.push_back({"Back", [] { screen = L.back; }});
        return r;
    }
    if (screen == SAVES) {
        std::vector<Item> r = {{"Current save", ask_current}, {"Import a save", [] { browse(&import_from, true); }},
                               {"Open the folder", [] {
                                    std::error_code ec;
                                    const fs::path p = profile();
                                    fs::create_directories(p, ec);
                                    ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                                }}};
        for (const Save &s : V.kept) r.push_back({s.automatic ? "Automatic backup" : "Backup", [s] { ask_kept(s); }});
        return r;
    }
    const bool found = U.state == Up::FOUND;
    const Item update = {unfinished ? "Finish update" : found ? "Update to " + U.version : "Check for updates",
                         unfinished || found ? ask_update : check_updates, 8};
    if (!has_game) {
        std::vector<Item> r = {
            {"Install game", [] {           // the unpacked data of an earlier try is enough to go on
                 std::error_code ec;
                 if (no_project()) return;
                 if (fs::exists(root / "targets/romfs/index.json", ec)) install(L"");
                 else open_install();
             }, 7},
            {"Upscaler files", [] { screen = FILES, focus[FILES] = 0; }, 5},
            {"Quit", ask_quit, 6},
        };
        if (release && !managed) r.insert(r.begin() + 1, update);
        return r;
    }
    std::vector<Item> r = {
        {"Play", [] { start_game(L""); }},
        {"Settings", open_settings, 1},
        {"Saves", open_saves, 9},
        release ? update : Item{"Update build", [] { if (!no_project()) run("Update build", python(L"tools/dev_build.py --progress"), root); }, 2},
        {"Compile build", [] {
            if (no_project()) return;
            ask("Compile everything again?", "The whole game is made again from your dump. It takes long and uses the processor fully: "
                "keep the PC plugged in. Your saves and settings are not touched.",
                {{"Start", [] { run("Compile build", python(L"tools/dev_build.py --full --progress"), root); }}, {"Cancel", close_question}});
        }, 3},
        {"Compile shaders", [] {
            std::error_code ec;
            if (has_game && !fs::exists(dir / "shader-prepared.bin", ec) && !fs::exists(dir / "pipeline-keys.bin", ec))   // the installation's list, the game's list
                ask("No shaders to compile yet", "The game makes each shader when it first appears and remembers it. Come back here after "
                    "a change of graphics card or driver.", {{"OK", close_question}});
            else if (has_game) run("Compile shaders", quoted(dir / "tacticbunnies.exe") + L" --compile-shaders", dir);
            else no_game();
        }, 4},
        {"Upscaler files", [] { screen = FILES, focus[FILES] = 0; }, 5},
        {"Quit", ask_quit, 6},
    };
    if (release && managed) r.erase(r.begin() + 3);
    return r;
}

static void tab(int d) {
    if (const int n = (int)groups.size()) group_index = (group_index + d + n) % n, focus[SETTINGS] = 0;
}

static void back() {                        // B, Esc and the left prompt: one step back, on every page
    if (screen == HOME) ask_quit();
    else if (screen == BROWSE) screen = L.back;
    else if (screen != JOB) screen = HOME;
    else if (!J.running) look(), screen = HOME;
    else if (J.hold) return;
    else ask("Stop this work?", "What is finished so far is kept: starting it again continues from there.",
             {{"Keep going", close_question}, {"Stop", stop_job}});
}

static std::string info(int i) {
    switch (i) {
    case 0: return "Start the game.\n\nBuild of " + built;
    case 1: return "The same settings as in the game. Changes save automatically.\n\nPress F1 in the game to give keys and buttons other actions.";
    case 2: return "Compile only the source files that changed, for example after an edit or a new copy of the project.\n\n" +
                   (root.empty() ? "Not available: the project folder is not here."
                    : newer ? std::to_string(newer) + (newer == 1 ? " source file is" : " source files are") + " newer than this build."
                            : std::string("This build is up to date with the source on this PC.")) +
                   "\n\nThis is a copy of the repository: git fetches new versions.";
    case 3: return "Make the whole game again from your dump: translate the game code, then compile all of it. "
                   "This takes 15 to 25 minutes.\n\nUse it when there is "
                   "no build yet or when a build is broken. It can be stopped and continued.";
    case 4: return "Prepare every shader of the game for the graphics card in use, so that the game does not do it while you play.\n\n"
                   "A new installation does not need it. Use it after switching to another graphics card. It takes up to ten minutes and "
                   "can be stopped and continued.";
    case 5: {
        std::string s = "The DLLs of the upscalers, downloaded from their makers.\n";
        for (const Vendor &v : vendors) s += std::string("\n") + v.name + ": " + (there(v) ? "installed" : "not installed");
        return s;
    }
    case 8: return update_info();
    case 9: return "Back up, restore, import and delete saves.\n\nThe game itself keeps the last three saves it replaced.";
    case 7: return "Make the game from your own copy of Mario + Rabbids Kingdom Battle, version 1.9.5.\n\nThis takes 15 to 25 minutes, once. "
                   "No game files come with TacticBunnies, and none of yours leave this PC.";
    default: return "Close the launcher.";
    }
}

// The home page: the menu turned as the game's own, a card about the chosen entry beside it.
static void home(const std::vector<Item> &it, int f, bool top) {
    slab(-120, 16, 820, 216, -5, 14, "TacticBunnies", 88, 170, 72,
         {{832, 36, 22, 1}, {858, 86, 18, .8f}, {830, 136, 22, .9f}, {882, 56, 14, .55f}, {866, 176, 16, .6f}, {906, 120, 10, .35f}});
    sticker(560, 150, -5, "VERSION " + version());
    if (unfinished) sticker(716, 136, -5, "UPDATE NOT FINISHED");
    else if (U.state == Up::FOUND) sticker(716, 136, -5, U.version + " AVAILABLE");
    const int from = dl->VtxBuffer.Size;
    hit_deg = -8, hit_px = 70, hit_py = 268;
    float y = 268;
    const float gap = std::min(50.f, 318.f / (float)it.size());   // eight entries stay clear of the prompts
    for (int i = 0; i < (int)it.size(); i++) {
        const std::string s = up(it[(size_t)i].label);
        if (i == f) {                       // a white block on a yellow shadow, a blue cursor before it
            const float w = 92 + width(f_menu, s, 36);
            block(70, y, w, 60, 6.4f, WHITE, YELLOW, 8);
            dl->AddTriangleFilled(P(98, y + 20), P(112, y + 30), P(98, y + 40), BLUE);
            text(f_menu, 128, mid(f_menu, y + 30, 36), NAVY, s, 0, 36);
            hit(64, y, w + 12, 60, i, it[(size_t)i].act);
            y += gap + 20;
        } else {                            // italic white capitals on a hard shadow
            const int t = dl->VtxBuffer.Size;
            text(f_menu, 99, mid(f_menu, y + 23, 28) + 3, IM_COL32(0, 42, 110, 255), s, 0, 28);
            text(f_menu, 96, mid(f_menu, y + 23, 28), i + 1 == (int)it.size() ? PALE : it[(size_t)i].info == 8 && (unfinished || U.state == Up::FOUND) ? YELLOW : WHITE, s, 0, 28);
            shear(t, 0.14f, y + 23);
            hit(70, y, width(f_menu, s, 28) + 52, gap - 4, i, it[(size_t)i].act);
            y += gap;
        }
    }
    tilt(from, -8, P(70, 268));
    hit_deg = 0;

    std::string head, warn;                 // the shader cache's trouble, if it has any
    if (cache_status == CACHE_FALLBACK)
        head = "Using a backup shader cache", warn = "The original folder failed a read/write check. Shaders are stored in "
                                                    "%LOCALAPPDATA%\\TacticBunnies\\shader-cache and may compile again on first use.";
    else if (cache_status == CACHE_UNAVAILABLE)
        head = "Shader cache unavailable", warn = "Both shader cache folders failed a read/write check. Check free space and "
                                                  "folder permissions. Some shaders may fail to compile.";
    const std::string name = it[(size_t)f].label, body = info(it[(size_t)f].info), upscaler = cfg_value("TB_UPSCALING");
    const float bh = para(f_body, 0, 0, 0, body, 426, 17, 1.35f, false);
    const float wh = warn.empty() ? 0 : 28 + para(f_body, 0, 0, 0, warn, 426, 15, 1.35f, false) + 6;
    const float x = 688, h = 120 + bh + wh + 88, cy = std::max(236.f, 612 - h);   // grows upwards, above the prompts
    slant(x + 13, cy, 510, h, 13, CARD);
    slant(x + 30, cy + h - 6, 476, 6, 1, CYAN);
    const ImVec2 c = P(x + 64, cy + 8);     // the yellow badge on the card's corner
    dl->AddCircleFilled({c.x + 6 * S, c.y + 10 * S}, 59 * S, DEEP), dl->AddCircleFilled(c, 59 * S, WHITE), dl->AddCircleFilled(c, 52 * S, YELLOW);
    dl->AddTriangleFilled(P(x + 50, cy - 11), P(x + 80, cy + 8), P(x + 50, cy + 27), NAVY);
    const std::string t = big(name);
    text(f_title, x + 140, cy + 30, WHITE, t, 0, fit(f_title, t, 56, 356));
    float at = cy + 108;
    at += para(f_body, x + 52, at, SOFT, body, 426, 17, 1.35f) + 16;
    if (!warn.empty()) {
        text(f_head, x + 52, at, cache_status == CACHE_FALLBACK ? YELLOW : RED, head, 0, 17);
        at += 28 + para(f_body, x + 52, at + 28, SOFT, warn, 426, 15, 1.35f) + 6;
    }
    const std::string facts[][2] = {{"1.9.5", "GAME"},
                                    {cache_status == CACHE_PRIMARY ? "OK" : cache_status == CACHE_FALLBACK ? "BACKUP" : "FAILED", "SHADER CACHE"},
                                    {upscaler == "xess" ? "XeSS" : upscaler == "fsr3" ? "FSR 3" : upscaler == "fsr4" ? "FSR 4" : up(upscaler), missing(upscaler) ? "NOT INSTALLED" : "UPSCALING"}};
    for (int i = 0; i < 3; i++) {
        const float fx = x + 52 + (float)i * 146;
        box(fx, at, 134, 2, IM_COL32(0, 182, 255, 128));
        text(f_num, fx, at + 12, YELLOW, big(facts[i][0]), 0, fit(f_num, big(facts[i][0]), 30, 134));
        spaced(f_small, 12, fx, at + 48, MUTED, facts[i][1], 0.16f);
    }
    if (top) prompts({{Btn::B, "Quit", back}}, {{Btn::UPDOWN, "Choose", nullptr}, {Btn::A, "Select", it[(size_t)f].act}});
}

static void settings(int &f, bool top) {
    static constexpr int ROWS = 7;
    static int first;
    page_slab("Settings");
    sticker(410, 100, -4, "SAVED AUTOMATICALLY");
    rect(LX, 168, RX - LX, 56, STRIP);      // the tabs: LB/RB (Q/E) or a click, never the d-pad
    rect(LX, 168, RX - LX, 3, CYAN), rect(LX, 223, RX - LX, 1, IM_COL32(255, 255, 255, 30));
    if (groups.empty()) {
        text(f_body, 76, 262, SOFT, "Reading the settings...", 0, 19);
        if (top) prompts({{Btn::B, "Back", back}}, {});
        return;
    }
    const float lw = glyph(0, 0, Btn::LB, false), rw = glyph(0, 0, Btn::RB, false), tw = 1060.f / (float)groups.size();
    glyph(44, 197, Btn::LB), hit(36, 171, lw + 16, 52, -1, [] { tab(-1); });
    glyph(1236 - rw, 197, Btn::RB), hit(1228 - rw, 171, rw + 16, 52, -1, [] { tab(1); });
    for (int i = 0; i < (int)groups.size(); i++) {
        const float x = 110 + (float)i * tw;
        const std::string s = up(groups[(size_t)i].name);
        if (i == group_index) {
            block(x + 4, 180, tw - 8, 34, 4, WHITE, YELLOW, 5);
            text(f_head, x + (tw - width(f_head, s, 17)) / 2, mid(f_head, 197, 17), NAVY, s, 0, 17);
        } else {
            text(f_head, x + (tw - width(f_head, s, 17)) / 2, mid(f_head, 197, 17), top && over(x, 171, tw, 52) ? WHITE : PALE, s, 0, 17);
        }
        hit(x, 171, tw, 52, -1, [i] { group_index = i, focus[SETTINGS] = 0; });
    }
    const SettingsGroup &g = groups[(size_t)group_index];
    const int n = (int)g.rows.size(), step = (int)log_scroll;   // the wheel and the right stick move the choice
    log_scroll -= (float)step, f = std::clamp(f - step, 0, n - 1);
    first = std::clamp(first, std::max(0, f - ROWS + 1), f), first = std::clamp(first, 0, std::max(0, n - ROWS));
    for (int i = first; i < std::min(n, first + ROWS); i++) {   // the chosen row white on a yellow shadow, its value between arrows
        const Setting &row = g.rows[(size_t)i];
        const bool on = i == f;
        const float y = 250 + (float)(i - first) * 54, cy = y + 24, px = on ? 20 : 18;
        const std::string v = up(row.value);
        const float vx = fit(f_head, v, px, 236);
        if (on) block(48, y - 3, 772, 54, 6, WHITE, YELLOW, 7);
        else slant(48, y, 772, 48, 5, IM_COL32(4, 20, 66, 204));
        const ImU32 ink = row.off ? MUTED : on ? NAVY : WHITE;
        text(f_head, 76, mid(f_head, cy, px), ink, up(row.name), 0, px);
        text(f_head, 660 - width(f_head, v, vx) / 2, mid(f_head, cy, vx), row.off || on ? ink : IM_COL32(207, 224, 255, 255), v, 0, vx);
        if (!row.off) {
            if (on) arrow(524, cy, -1, BLUE, 0.7f), arrow(796, cy, 1, BLUE, 0.7f);
            hit(490, y, 60, 48, i, [i] { change_setting(i, -1); });
            hit(770, y, 50, 48, i, [i] { change_setting(i, 1); });
        }
        hit(48, y, 772, 48, i, [i] { change_setting(i, 2); });
    }
    if (n > ROWS) {
        const float h = ROWS * 54 - 6, th = h * ROWS / (float)n, ty = 250 + (h - th) * (float)first / (float)(n - ROWS);
        box(838, 250, 5, h, IM_COL32(255, 255, 255, 40), 2), box(838, ty, 5, th, CYAN, 2);
    }
    const Setting &row = g.rows[(size_t)f];  // the chosen setting: what it does
    slant(866, 250, 358, 372, 8, CARD);
    spaced(f_small, 13, 890, 270, CYAN, up(row.name), 0.12f);
    text(f_head, 890, 292, YELLOW, up(row.value), 0, fit(f_head, up(row.value), 24, 310));
    std::string note = row.note;
    if (const Vendor *m = row.key == "TB_UPSCALING" ? missing(cfg_value("TB_UPSCALING")) : nullptr)
        note = std::string(m->name) + " is not installed: \"Upscaler files\" on the main page downloads it. Until then the game runs without an upscaler.\n\n" + note;
    if (groups.size() == 1) note += "\n\nThe game did not answer, so only the launcher's own settings are here. \"Compile build\" on the main page can repair it.";
    float px = 16;                          // a long text gets smaller letters
    while (px > 11 && para(f_body, 890, 334, SOFT, note, 316, px, 1.3f, false) > 280) px--;
    para(f_body, 890, 334, SOFT, note, 316, px, 1.3f);
    if (top)
        prompts({{Btn::B, "Back", back}, {Btn::BUMPERS, "Switch tab", [] { tab(1); }}},
                {{Btn::UPDOWN, "Choose", nullptr}, {Btn::LEFTRIGHT, "Change", nullptr}});
}

static std::string tail(ImFont *f, const std::string &s, float px, float room) {   // the end of a long path
    size_t i = 0;
    while (i < s.size() && width(f, (i ? "..." : "") + s.substr(i), px) > room)
        do i++; while (i < s.size() && ((unsigned char)s[i] & 0xC0) == 0x80);
    return (i ? "..." : "") + s.substr(i);
}

static void install_page(const std::vector<Item> &it, int f, bool top) {
    static const char *const help[] = {
        "Two ways to hand over your own copy of the game, version 1.9.5.\n\nAn extracted folder needs no keys. An XCI or NSP file needs the "
        "prod.keys of your console.",
        "The folder that holds the folders \"exefs\" and \"romfs\", extracted from your game with the update 1.9.5 applied.",
        "Your dump of the game: an XCI or NSP file.\n\nCompressed NSZ and XCZ files have to be unpacked first.",
        "The update 1.9.5 as an NSP file.\n\nLeave it empty when the game file already contains the update.",
        "The keys dumped from your own console. They are read where they are, never copied.",
        "Checks the PC and the game, then makes the game. 7 GB of free space are needed."};
    page_slab("Install game");
    sticker(420, 102, -4, "YOUR OWN COPY, VERSION 1.9.5");
    const int n = (int)it.size();
    for (int i = 0; i < n; i++) {
        const bool on = i == f, last = i == n - 1;
        const float y = 214 + (float)i * 66 + (last ? 20.f : 0), cy = y + 27, px = on ? 20 : 18;
        const float w = last ? 300 : 832;
        if (on) block(48, y - 3, w, 60, 6, WHITE, YELLOW, 7);
        else slant(48, y, w, 54, 5, last ? CYAN : IM_COL32(4, 20, 66, 204));
        const ImU32 ink = on ? NAVY : WHITE;
        text(f_head, 76, mid(f_head, cy, px), ink, up(it[(size_t)i].label), 0, px);
        if (!last) {
            const fs::path &p = !G.packages ? G.folder : i == 1 ? G.game : i == 2 ? G.update : G.keys;
            const std::string v = !i ? G.packages ? "XCI or NSP file" : "Extracted folder"
                                  : !p.empty() ? tail(f_body, utf8(p), 17, 540) : G.packages && i == 2 ? "Optional" : "Choose...";
            text(i ? f_body : f_head, i ? 856 - width(f_body, v, 17) : 738 - width(f_head, v, 17) / 2, mid(f_body, cy, 17), ink, v, 0, 17);
        }
        if (!i) {                           // two values: either arrow changes to the other one
            if (on) arrow(626, cy, -1, BLUE, 0.7f), arrow(850, cy, 1, BLUE, 0.7f);
            hit(600, y, 280, 54, i, it[0].act);
        }
        hit(48, y, w, 54, i, it[(size_t)i].act);
    }
    slant(920, 214, 304, 330, 8, CARD);
    spaced(f_small, 13, 944, 238, CYAN, up(it[(size_t)f].label), 0.12f);
    para(f_body, 944, 270, SOFT, help[f == n - 1 ? 5 : !f ? 0 : G.packages ? f + 1 : 1], 256, 16, 1.4f);
    if (!top) return;
    if (f) prompts({{Btn::B, "Back", back}}, {{Btn::UPDOWN, "Choose", nullptr}, {Btn::A, "Select", it[(size_t)f].act}});
    else prompts({{Btn::B, "Back", back}}, {{Btn::UPDOWN, "Choose", nullptr}, {Btn::LEFTRIGHT, "Change", it[0].act}});
}

static void browse_page(const std::vector<Item> &it, int &f, bool top) {
    static constexpr int ROWS = 9;
    static int first;
    const int n = (int)it.size(), step = (int)log_scroll;   // the wheel and the right stick move the choice
    log_scroll -= (float)step, f = std::clamp(f - step, 0, n - 1);
    first = std::clamp(first, std::max(0, f - ROWS + 1), f);
    first = std::clamp(first, 0, std::max(0, n - ROWS));
    page_slab(L.folder ? "Choose a folder" : "Choose a file");
    sticker(420, 102, -4, L.back == SAVES ? "A SAVE OR A TACTICBUNNIES FOLDER" : L.folder ? "THE FOLDER WITH EXEFS AND ROMFS" : L.into == &G.keys ? "PROD.KEYS" : "XCI OR NSP");
    text(f_body, 76, 174, SOFT, L.at.empty() ? "This PC" : tail(f_body, utf8(L.at), 17, 1100), 0, 17);
    const int fixed = L.at.empty() ? 0 : L.folder ? 2 : 1, dirs = fixed + (int)L.dirs.size();
    for (int i = first; i < std::min(n, first + ROWS); i++) {
        const bool on = i == f;
        const float y = 208 + (float)(i - first) * 48, cy = y + 21;
        if (on) block(48, y - 2, 1140, 46, 5, WHITE, YELLOW, 6);
        else slant(48, y, 1140, 42, 4, i < fixed ? CARD : IM_COL32(4, 20, 66, 204));
        const ImU32 ink = on ? NAVY : i < fixed ? CYAN : WHITE;
        if (i >= fixed && i < dirs) box(74, cy - 9, 11, 5, YELLOW, 2), box(74, cy - 6, 24, 15, on ? AMBER : YELLOW, 2);   // a folder
        text(i < fixed ? f_head : f_body, i < fixed ? 76 : 110, mid(f_body, cy, 18), ink, tail(f_body, it[(size_t)i].label, 18, 1040), 0, 18);
        hit(48, y, 1140, 42, i, it[(size_t)i].act);
    }
    if (n > ROWS) {
        const float th = std::max(20.f, 426.f * ROWS / (float)n), ty = 208 + (426 - th) * (float)first / (float)(n - ROWS);
        box(1210, 208, 5, 426, IM_COL32(255, 255, 255, 40), 2), box(1210, ty, 5, th, CYAN, 2);
    }
    if (top) prompts({{Btn::B, "Cancel", back}}, {{Btn::UPDOWN, "Choose", nullptr}, {Btn::A, "Open", it[(size_t)f].act}});
}

static void saves_page(const std::vector<Item> &it, int f, bool top) {
    static constexpr int ROWS = 8;
    static int first;
    const int n = (int)it.size();
    first = std::clamp(first, std::max(0, f - ROWS + 1), f), first = std::clamp(first, 0, std::max(0, n - ROWS));
    page_slab("Saves");
    sticker(410, 100, -4, V.kept.empty() ? "NO BACKUPS YET" : std::to_string(V.kept.size()) + (V.kept.size() == 1 ? " BACKUP" : " BACKUPS"));
    const Save *chosen = nullptr;
    for (int i = first; i < std::min(n, first + ROWS); i++) {
        const bool on = i == f;
        const Save *s = !i ? V.any ? &V.now : nullptr : i > 2 ? &V.kept[(size_t)i - 3] : nullptr;
        const float y = 206 + (float)(i - first) * 54, cy = y + 24, px = on ? 20 : 18;
        if (on) block(48, y - 3, 832, 54, 6, WHITE, YELLOW, 7), chosen = s;
        else slant(48, y, 832, 48, 5, i < 3 ? CARD : IM_COL32(4, 20, 66, 204));
        text(f_head, 76, mid(f_head, cy, px), on ? NAVY : i < 3 ? CYAN : WHITE, up(it[(size_t)i].label), 0, px);
        const std::string v = s ? stamp(s->time) : !i ? "None yet" : "";
        text(f_body, 852 - width(f_body, v, 17), mid(f_body, cy, 17), on ? NAVY : WHITE, v, 0, 17);
        hit(48, y, 832, 48, i, it[(size_t)i].act);
    }
    if (n > ROWS) {
        const float th = std::max(20.f, 426.f * ROWS / (float)n), ty = 206 + (426 - th) * (float)first / (float)(n - ROWS);
        box(893, 206, 5, 426, IM_COL32(255, 255, 255, 40), 2), box(893, ty, 5, th, CYAN, 2);
    }
    slant(920, 206, 304, 330, 8, CARD);
    spaced(f_small, 13, 944, 230, CYAN, up(it[(size_t)f].label), 0.12f);
    float y = 262;
    if (chosen) {
        y += para(f_head, 944, y, YELLOW, stamp(chosen->time), 256, 19, 1.3f) + 4;
        y += para(f_body, 944, y, MUTED, std::to_string((chosen->size + 1023) / 1024) + " KB", 256, 15, 1.4f) + 14;
    }
    para(f_body, 944, y, SOFT, !f ? V.any ? "The game continues with this save. Select it to back it up or to begin again." : "The game makes a save when you start playing."
         : f == 1 ? "Continue with a save from another folder: a backup you copied, or another TacticBunnies folder.\n\nThe current save is kept as a backup."
         : f == 2 ? "Shows the save files in Windows Explorer, for example to copy them to another drive."
         : chosen && chosen->automatic ? "Kept by the game when it wrote a newer save. It keeps the last three." : "Stays here until you delete it.", 256, 16, 1.4f);
    if (top) prompts({{Btn::B, "Back", back}}, {{Btn::UPDOWN, "Choose", nullptr}, {Btn::A, "Select", it[(size_t)f].act}});
}

static void files(const std::vector<Item> &it, int f, bool top) {
    page_slab("Upscaler files");
    sticker(420, 102, -4, "OPTIONAL DOWNLOADS");
    for (int i = 0; i < 3; i++) {           // three cards; the chosen one white and lifted
        const Vendor &v = vendors[i];
        const bool on = i == f, got = there(v);
        const float x = 72 + (float)i * 392, y = on ? 192 : 206, sy = y + 334;
        if (on) block(x, y, 352, 390, 20, WHITE, YELLOW, 10);
        else block(x, y, 352, 390, 20, CARD, IM_COL32(0, 58, 140, 255), 8);
        const std::string name = v.name;
        const size_t sp = name.find(' ');
        spaced(f_small, 13, x + 40, y + 36, on ? BLUE : CYAN, up(name.substr(0, sp)), 0.16f);
        text(f_title, x + 38, y + 60, on ? NAVY : WHITE, big(name.substr(sp + 1)), 0, 64);
        para(f_body, x + 40, y + 142, on ? NAVY : SOFT, v.note, 280, 16, 1.4f);
        const ImU32 ink = on ? NAVY : WHITE;
        if (got) {
            const ImVec2 c = P(x + 54, sy);
            dl->AddCircleFilled(c, 14 * S, GREEN);
            dl->PathLineTo(P(x + 47, sy)), dl->PathLineTo(P(x + 52, sy + 5)), dl->PathLineTo(P(x + 61, sy - 5));
            dl->PathStroke(WHITE, 0, 3 * S);
            text(f_num, x + 78, mid(f_num, sy, 28), ink, "INSTALLED", 0, 28);
        } else {
            float gx = x + 40;
            if (on) gx += glyph(gx, sy, Btn::A) + 10;
            text(f_num, gx, mid(f_num, sy, 30), on ? NAVY : YELLOW, "GET IT", 0, 30);
            text(f_num, x + 312 - width(f_num, v.size, 24), mid(f_num, sy, 24), on ? BLUE : PALE, v.size, 0, 24);
        }
        hit(x - 20, y, 392, 390, i, it[(size_t)i].act);
    }
    if (top) prompts({{Btn::B, "Back", back}}, {{Btn::LEFTRIGHT, "Choose", nullptr}, {Btn::A, "Select", it[(size_t)f].act}});
}

static void job(bool top) {
    std::lock_guard l(J.m);
    const bool run = J.running, ok = !run && !J.code;
    page_slab(run ? "Working" : ok ? "Finished" : J.stopped ? "Stopped" : "Did not finish");
    sticker(420, 102, -4, up(J.title));
    const Uint64 sec = ((run ? SDL_GetTicks() : J.t1) - J.t0) / 1000;
    const float part = ok ? 1 : J.part;
    const bool known = ok || J.total || J.to > 0;
    char t[32], b[32];
    snprintf(t, sizeof t, "%d:%02d", (int)(sec / 60), (int)(sec % 60));
    snprintf(b, sizeof b, "%d%%", (int)(part * 100));
    const std::string figure = known ? b : t;   // the share done, else the time when there is no count
    text(f_huge, 72, 186, DEEP, figure), text(f_huge, 64, 178, WHITE, figure);
    std::string s = run ? J.phase : ok ? "Finished." : J.stopped ? "Stopped. Start it again to continue." : "It did not finish. The last lines say why.";
    if (run && J.total && J.to <= 0) snprintf(b, sizeof b, ": %d of %d", J.done, J.total), s += b;
    para(f_head, 72, 372, run || ok || J.stopped ? WHITE : RED, s, 470, 21, 1.3f);
    const ImVec2 c = P(84, 470);            // a clock before the time taken
    dl->AddCircle(c, 11 * S, PALE, 0, 2.5f * S);
    dl->AddLine(c, P(84, 463), PALE, 2.5f * S), dl->AddLine(c, P(90, 470), PALE, 2.5f * S);
    text(f_head, 104, mid(f_head, 470, 19), PALE, t, 0, 19);

    slant(584, 180, 624, 300, 8, CARD);     // the last lines of the output; the right stick scrolls them
    spaced(f_small, 13, 612, 198, CYAN, "LOG", 0.16f);
    const int rows = 10, n = (int)J.lines.size();
    log_scroll = std::clamp(log_scroll, 0.f, (float)std::max(0, n - rows));
    const int first = std::max(0, n - rows - (int)log_scroll);
    dl->PushClipRect(P(600, 222), P(1180, 474), true);
    for (int i = first; i < std::min(n, first + rows); i++)
        text(f_body, 612, 228 + (float)(i - first) * 24, i == n - 1 ? WHITE : MUTED, J.lines[(size_t)i], 0, 15);
    dl->PopClipRect();
    if (n > rows) {                         // where the lines shown are in the whole output
        const float th = std::max(20.f, 240.f * rows / (float)n), ty = 228 + (240 - th) * (float)first / (float)(n - rows);
        box(1188, 228, 4, 240, IM_COL32(255, 255, 255, 30), 2), box(1188, ty, 4, th, CYAN, 2);
    }

    slant(69, 527, 1142, 50, 6.2f, WHITE);  // the progress bar: a white edge, a navy track, yellow stripes
    slant(72, 530, 1136, 44, 5.5f, CARD);
    if (part > 0) {
        const float fw = std::max(20.f, 1136 * part);
        slant(72, 530, fw, 44, 5.5f, YELLOW);
        dl->PushClipRect(P(80, 530), P(64 + fw, 574), true);   // clear of the slanted ends
        for (float x = 72; x < 72 + fw; x += 32) slant(x, 530, 14, 44, 11, IM_COL32(242, 183, 0, 255));
        dl->PopClipRect();
    }
    if (top && run && J.hold) prompts({}, {{Btn::RSTICK, "Scroll the log", nullptr}});
    else if (top) prompts({{Btn::B, run ? "Stop" : "Back", back}}, {{Btn::RSTICK, "Scroll the log", nullptr}});
}

// A question on a yellow banner across the page; its answers are the only thing left to reach.
static void question() {
    hits.clear();
    dl->AddRectFilled({0, 0}, {OX * 2 + W * S, OY * 2 + H * S}, IM_COL32(2, 10, 40, 189));
    const int n = (int)Q.items.size();
    const float icon = std::max(glyph(0, 0, Btn::A, false), glyph(0, 0, Btn::B, false));   // Enter is wider than A
    std::vector<float> need;
    float sum = 26 * (float)(n - 1);
    for (const Item &a : Q.items) need.push_back(icon + 62 + spaced(f_head, 17, 0, 0, 0, up(a.label), 0.06f, false)), sum += need.back();
    const bool stack = sum > 900;           // answers too long for one row go under each other
    const float bh = std::max(236.f, 140 + para(f_body, 0, 0, 0, Q.body, 880, 19, 1.4f, false));
    const float ah = stack ? (float)n * 62 - 12 : 50, top = std::max(30.f, (630 - bh - 28 - ah) / 2);
    const int from = dl->VtxBuffer.Size;
    hit_deg = -3, hit_px = 640, hit_py = top + bh / 2;
    rect(LX - 40, top + 14, RX - LX + 80, bh, DEEP), rect(LX - 40, top, RX - LX + 80, bh, YELLOW);
    const ImVec2 c = P(82, top + 90);
    dl->AddCircleFilled(c, 57 * S, WHITE), dl->AddCircleFilled(c, 50 * S, NAVY);
    text(f_title, 82 - width(f_title, "?", 64) / 2, mid(f_title, top + 92, 64), WHITE, "?", 0, 64);
    const std::string t = big(Q.title);
    text(f_title, 170, top + 34, NAVY, t, 0, fit(f_title, t, 54, 1040));
    para(f_body, 172, top + 104, NAVY, Q.body, 880, 19, 1.4f);
    float x = 172, y = top + bh + 28;
    for (int i = 0; i < n; i++) {
        const bool on = i == Q.focus;
        const auto *act = Q.items[(size_t)i].act.target<void (*)()>();   // B stands on the answer that does what B does
        const Btn btn = on ? Btn::A : act && *act == close_question ? Btn::B : Btn::NONE;
        const std::string s = up(Q.items[(size_t)i].label);
        const float w = stack ? 600 : need[(size_t)i], gw = btn == Btn::NONE ? 0 : glyph(0, 0, btn, false) + 14;
        if (on) block(x, y, w, 50, 5, WHITE, YELLOW, 6);
        else slant(x, y, w, 50, 5, CYAN), slant(x + 2, y + 2, w - 4, 46, 4.6f, CARD);
        const float tx = x + (w - gw - spaced(f_head, 17, 0, 0, 0, s, 0.06f, false)) / 2;
        if (gw) glyph(tx, y + 25, btn);
        spaced(f_head, 17, tx + gw, mid(f_head, y + 25, 17), on ? NAVY : WHITE, s, 0.06f);
        hit(x - 5, y, w + 10, 50, i, Q.items[(size_t)i].act);
        if (stack) y += 62;
        else x += w + 26;
    }
    tilt(from, -3, P(640, top + bh / 2));
    hit_deg = 0;
    auto pick = [] { const auto a = Q.items[(size_t)Q.focus].act; a(); };   // a copy: the answer may ask something else
    if (n > 1) prompts({{Btn::B, "Cancel", close_question}}, {{stack ? Btn::UPDOWN : Btn::LEFTRIGHT, "Choose", nullptr}, {Btn::A, "Select", pick}});
    else prompts({{Btn::B, "Close", close_question}}, {{Btn::A, "Select", pick}});
}

static void draw() {
    hits.clear();
    const std::vector<Item> it = items();
    int &f = focus[screen];
    f = it.empty() ? 0 : std::clamp(f, 0, (int)it.size() - 1);
    const bool top = !Q.open;
    if (screen == HOME) home(it, f, top);
    else if (screen == SETTINGS) settings(f, top);
    else if (screen == FILES) files(it, f, top);
    else if (screen == INSTALL) install_page(it, f, top);
    else if (screen == BROWSE) browse_page(it, f, top);
    else if (screen == SAVES) saves_page(it, f, top);
    else job(top);
    if (Q.open) question();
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
    if (!n) return;
    int &f = focus[screen];
    f = std::clamp(f, 0, n - 1);
    const bool across = screen == FILES;   // the upscaler cards stand side by side
    if (k == K_UP || (across && k == K_LEFT)) f = (f + n - 1) % n;
    else if (k == K_DOWN || (across && k == K_RIGHT)) f = (f + 1) % n;
    else if (k == K_A) it[(size_t)f].act();
    else if (screen == INSTALL && !f) it[0].act();   // left and right change the source too
    else if (screen == SETTINGS) change_setting(f, k == K_LEFT ? -1 : 1);
}

static void mouse(float x, float y, bool click) {
    mouse_at = {x, y};
    for (const Hit &h : hits) {
        ImVec2 m = {x, y};
        if (h.deg) {                        // the pointer turned back by the turn the thing was drawn with
            const ImVec2 c = P(h.px, h.py);
            const float r = -h.deg * SDL_PI_F / 180, s = sinf(r), k = cosf(r);
            m = {c.x + (x - c.x) * k - (y - c.y) * s, c.y + (x - c.x) * s + (y - c.y) * k};
        }
        const ImVec2 a = P(h.x, h.y), b = P(h.x + h.w, h.y + h.h);
        if (m.x < a.x || m.y < a.y || m.x >= b.x || m.y >= b.y) continue;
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
    const std::string p = cfg_value("TB_PROMPTS");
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
    release = fs::exists(dir / "tools/dev_build.py", ec);
    if (release) {                          // the game is made below this folder
        fs::remove_all(dir / "update.old", ec);   // the files an update replaced while they were in use
        root = dir, dir /= "build/mrkb";
        fs::create_directories(dir, ec);
        cfg_ini_at(utf8(dir / "tacticbunnies.ini").c_str());
    }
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
    const char *under = SDL_getenv("RECOMPLAUNCHER");
    managed = under && !strcmp(under, "1");
    if (managed) _putenv("TB_UPDATE_CHECK=0");   // the settings page shows it as set from outside
    cfg_init();
    if (release && !root.empty() && strcmp(cfg_value("TB_UPDATE_CHECK"), "0")) check_updates();
    const char *cache = cfg_get("TB_SHADER_CACHE");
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
        settings_tick();
        if (after && !J.running) std::exchange(after, nullptr)();
        SetThreadExecutionState(J.running ? ES_CONTINUOUS | ES_SYSTEM_REQUIRED : ES_CONTINUOUS);   // no sleep in the middle of the work
        int w = 0, h = 0;
        SDL_GetRenderOutputSize(ren, &w, &h);
        if (w < 1 || h < 1 || SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED) { SDL_Delay(50); continue; }
        S = std::min((float)w / W, (float)h / H), OX = ((float)w - W * S) / 2, OY = ((float)h - H * S) / 2;
        LX = -OX / S, RX = ((float)w - OX) / S, TY = -OY / S, BY = ((float)h - OY) / S;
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
    while (J.running && J.hold) SDL_Delay(20);
    if (J.group) TerminateJobObject(J.group, 1);
    if (U.group) TerminateJobObject(U.group, 1);
    if (U.t.joinable()) U.t.join();
    if (R.t.joinable()) R.t.join();
    plat_child_stop(R.game);
    if (J.reader.joinable()) J.reader.join();
    checker.join();
    SDL_Quit();
    return 0;
}
