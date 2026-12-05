// QuestLHSync.exe: the SteamVR dashboard page. Started by the driver each session, exits with SteamVR.
// Reads the driver's status from the shared memory (qlhs_status.h), draws the page at 2x and downsamples
// (anti-aliased shapes and text), and sends the buttons back as commands: GDI, a Win32 window and the
// dashboard overlay on Windows; cairo and an X11 window on Linux (the dashboard overlay's texture path is
// DirectX-only, so Linux gets the desktop window the driver starts next to the driver library).
//   QuestLHSync --preview out.png [locked|acquiring|still|frozen|searching|nohmd]   renders a sample page, no VR
#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <shellapi.h>
#include <tlhelp32.h>
#undef small  // rpcndr.h (via d3d11.h): "#define small char"

#include <openvr.h>
#else
#include <cairo/cairo.h>
#include <cairo/cairo-xlib.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/cursorfont.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <thread>
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdarg>
#include <string>
#include <vector>

#include "../common/qlhs_status.h"

static const int W = 1280, H = 800, SS = 2;  // page size, supersampling

// ---------------------------------------------------------------- canvas
namespace col {
const uint32_t bg = 0x14161b, card = 0x1d2027, card2 = 0x252932, line = 0x30343e, text = 0xeceef2, dim = 0x9aa1ad,
               faint = 0x6b7280, green = 0x3ccf6e, amber = 0xffb224, red = 0xff5f57, blue = 0x5b8cff, grey = 0x8e93a0;
}

#ifdef _WIN32
struct Canvas {
  int w, h, stride;
  HDC dc;
  HBITMAP bmp;
  uint32_t *px;
  Canvas(int w_, int h_) : w(w_), h(h_), stride(w_) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    dc = CreateCompatibleDC(nullptr);
    bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&px, nullptr, 0);
    SelectObject(dc, bmp);
    SetBkMode(dc, TRANSPARENT);
  }
  ~Canvas() { DeleteDC(dc); DeleteObject(bmp); }
};

static COLORREF C(uint32_t rgb) { return RGB((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255); }

static std::wstring Wide(const char *s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
  std::wstring w(n ? n - 1 : 0, L'\0');
  if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
  return w;
}

struct Face {
  HFONT f;
  Face(int px, bool bold, bool mono) {
    const wchar_t *face = mono ? L"Cascadia Mono" : bold ? L"Segoe UI Semibold" : L"Segoe UI";
    f = CreateFontW(-px * SS, 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                    CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face);
  }
  ~Face() { DeleteObject(f); }
};

struct Painter {
  Canvas &c;
  explicit Painter(Canvas &cv) : c(cv) {}
  void Rect(int x, int y, int w, int h, uint32_t color, int r = 0) {
    HBRUSH b = CreateSolidBrush(C(color));
    HPEN p = CreatePen(PS_SOLID, 1, C(color));
    HGDIOBJ ob = SelectObject(c.dc, b), op = SelectObject(c.dc, p);
    if (r) RoundRect(c.dc, x * SS, y * SS, (x + w) * SS, (y + h) * SS, r * 2 * SS, r * 2 * SS);
    else Rectangle(c.dc, x * SS, y * SS, (x + w) * SS, (y + h) * SS);
    SelectObject(c.dc, ob); SelectObject(c.dc, op);
    DeleteObject(b); DeleteObject(p);
  }
  void Outline(int x, int y, int w, int h, uint32_t color, int r, int width = 1) {
    HPEN p = CreatePen(PS_SOLID, width * SS, C(color));
    HGDIOBJ ob = SelectObject(c.dc, GetStockObject(NULL_BRUSH)), op = SelectObject(c.dc, p);
    RoundRect(c.dc, x * SS, y * SS, (x + w) * SS, (y + h) * SS, r * 2 * SS, r * 2 * SS);
    SelectObject(c.dc, ob); SelectObject(c.dc, op);
    DeleteObject(p);
  }
  void Dot(int cx, int cy, int r, uint32_t color) { Rect(cx - r, cy - r, 2 * r, 2 * r, color, r); }
  void Line(int x0, int y0, int x1, int y1, uint32_t color, int width) {
    HPEN p = CreatePen(PS_SOLID, width * SS, C(color));
    HGDIOBJ op = SelectObject(c.dc, p);
    MoveToEx(c.dc, x0 * SS, y0 * SS, nullptr);
    LineTo(c.dc, x1 * SS, y1 * SS);
    SelectObject(c.dc, op);
    DeleteObject(p);
  }
  // text; align 0 left, 1 center, 2 right (x is the anchor). returns the width
  int Text(int x, int y, const std::string &s, const Face &f, uint32_t color, int align = 0, int maxw = 0) {
    HGDIOBJ of = SelectObject(c.dc, f.f);
    SetTextColor(c.dc, C(color));
    SIZE sz;
    std::wstring t = Wide(s.c_str());
    GetTextExtentPoint32W(c.dc, t.c_str(), (int)t.size(), &sz);
    if (maxw > 0)
      while (sz.cx > maxw * SS && t.size() > 2) {
        t = t.substr(0, t.size() - 2) + L"…";
        GetTextExtentPoint32W(c.dc, t.c_str(), (int)t.size(), &sz);
      }
    int px = x * SS - (align == 1 ? sz.cx / 2 : align == 2 ? sz.cx : 0);
    TextOutW(c.dc, px, y * SS, t.c_str(), (int)t.size());
    SelectObject(c.dc, of);
    return sz.cx / SS;
  }
  int TextWidth(const std::string &s, const Face &f) {
    HGDIOBJ of = SelectObject(c.dc, f.f);
    SIZE sz;
    std::wstring t = Wide(s.c_str());
    GetTextExtentPoint32W(c.dc, t.c_str(), (int)t.size(), &sz);
    SelectObject(c.dc, of);
    return sz.cx / SS;
  }
};
#else
struct Canvas {
  int w, h, stride;
  cairo_surface_t *s;
  cairo_t *cr;
  uint32_t *px;
  Canvas(int w_, int h_) : w(w_), h(h_) {
    s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cr = cairo_create(s);
    px = (uint32_t *)cairo_image_surface_get_data(s);
    stride = (int)cairo_image_surface_get_stride(s) / 4;
  }
  ~Canvas() {
    cairo_destroy(cr);
    cairo_surface_destroy(s);
  }
};

struct Face {
  int px;
  bool bold, mono;
  Face(int px_, bool bold_, bool mono_) : px(px_), bold(bold_), mono(mono_) {}
};

static constexpr double kPi = 3.14159265358979;

static void RRect(cairo_t *cr, double x, double y, double w, double h, double r) {
  if (r > w / 2) r = w / 2;
  if (r > h / 2) r = h / 2;
  cairo_new_sub_path(cr);
  cairo_arc(cr, x + w - r, y + r, r, -kPi / 2, 0);
  cairo_arc(cr, x + w - r, y + h - r, r, 0, kPi / 2);
  cairo_arc(cr, x + r, y + h - r, r, kPi / 2, kPi);
  cairo_arc(cr, x + r, y + r, r, kPi, 1.5 * kPi);
  cairo_close_path(cr);
}

static double Ch(uint32_t c, int shift) { return ((c >> shift) & 255) / 255.0; }

struct Painter {
  Canvas &c;
  explicit Painter(Canvas &cv) : c(cv) {}
  void Rect(int x, int y, int w, int h, uint32_t color, int r = 0) {
    cairo_t *cr = c.cr;
    cairo_set_source_rgba(cr, Ch(color, 16), Ch(color, 8), Ch(color, 0), 1);
    cairo_new_path(cr);
    if (r) RRect(cr, x * SS, y * SS, w * SS, h * SS, r * SS);
    else cairo_rectangle(cr, x * SS, y * SS, w * SS, h * SS);
    cairo_fill(cr);
  }
  void Outline(int x, int y, int w, int h, uint32_t color, int r, int width = 1) {
    cairo_t *cr = c.cr;
    cairo_set_source_rgba(cr, Ch(color, 16), Ch(color, 8), Ch(color, 0), 1);
    cairo_set_line_width(cr, width * SS);
    cairo_new_path(cr);
    RRect(cr, x * SS, y * SS, w * SS, h * SS, r * SS);
    cairo_stroke(cr);
  }
  void Dot(int cx, int cy, int r, uint32_t color) { Rect(cx - r, cy - r, 2 * r, 2 * r, color, r); }
  void Line(int x0, int y0, int x1, int y1, uint32_t color, int width) {
    cairo_t *cr = c.cr;
    cairo_set_source_rgba(cr, Ch(color, 16), Ch(color, 8), Ch(color, 0), 1);
    cairo_set_line_width(cr, width * SS);
    cairo_new_path(cr);
    cairo_move_to(cr, x0 * SS, y0 * SS);
    cairo_line_to(cr, x1 * SS, y1 * SS);
    cairo_stroke(cr);
  }
  // text; align 0 left, 1 center, 2 right (x is the anchor). returns the width
  int Text(int x, int y, const std::string &s, const Face &f, uint32_t color, int align = 0, int maxw = 0) {
    cairo_t *cr = c.cr;
    Select(cr, f);
    std::string t = s;
    cairo_text_extents_t e;
    cairo_text_extents(cr, t.c_str(), &e);
    if (maxw > 0) {
      cairo_text_extents_t el;
      cairo_text_extents(cr, "…", &el);  // room for the ellipsis while shrinking
      bool cut = false;
      while (e.x_advance + el.x_advance > maxw * SS && t.size() > 3) {
        size_t k = t.size() - 1;
        while (k > 0 && ((unsigned char)t[k] & 0xC0) == 0x80) k--;  // back to the last code point's first byte
        t.erase(k);
        cairo_text_extents(cr, t.c_str(), &e);
        cut = true;
      }
      if (cut) t += "…";
    }
    cairo_set_source_rgba(cr, Ch(color, 16), Ch(color, 8), Ch(color, 0), 1);
    cairo_font_extents_t fe;
    cairo_font_extents(cr, &fe);  // GDI's TextOut y is the text's top, cairo's move_to is the baseline
    cairo_move_to(cr, x * SS - (align == 1 ? e.x_advance / 2 : align == 2 ? e.x_advance : 0), y * SS + fe.ascent);
    cairo_show_text(cr, t.c_str());
    return (int)(e.x_advance / SS);
  }
  int TextWidth(const std::string &s, const Face &f) {
    Select(c.cr, f);
    cairo_text_extents_t e;
    cairo_text_extents(c.cr, s.c_str(), &e);
    return (int)(e.x_advance / SS);
  }
  static void Select(cairo_t *cr, const Face &f) {
    cairo_select_font_face(cr, f.mono ? "Monospace" : "Sans", CAIRO_FONT_SLANT_NORMAL,
                           f.bold ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, f.px * SS);
  }
};
#endif

static std::string Fmt(const char *fmt, ...) {
  char b[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(b, sizeof b, fmt, ap);
  va_end(ap);
  return b;
}

static std::string Ago(double s) {
  if (s < 0) return "not yet";
  if (s < 1.5) return "now";
  if (s < 90) return Fmt("%.0f s ago", s);
  if (s < 5400) return Fmt("%.0f min ago", s / 60);
  return Fmt("%.1f h ago", s / 3600);
}

static std::string Dur(double s) {
  if (s < 90) return Fmt("%.0f s", s);
  if (s < 5400) return Fmt("%.0f min", s / 60);
  return Fmt("%.1f h", s / 3600);
}

// ---------------------------------------------------------------- page
struct Button { int x, y, w, h, cmd; std::string label; bool primary; };

struct Page {
  std::vector<Button> buttons;
  int hover = -1;
};

static void StateText(const QlhsStatus &s, bool stale, std::string &title, std::string &sub, uint32_t &color) {
  if (stale) { title = "Driver not running"; sub = "The QuestLHSync driver isn't updating. Restart SteamVR."; color = col::red; return; }
  switch (s.state) {
    case QLHS_NO_HMD:
      title = "Waiting for a Quest or Steam Frame";
      sub = s.hmd[0] ? "SteamVR's headset isn't a Quest Pro, 3, 3S or Steam Frame, so the lighthouse space is left alone."
                     : "Start your streaming app (Steam Link, Link, Air Link, Virtual Desktop, ALVR, ...).";
      color = col::grey;
      break;
    case QLHS_SEARCHING:
      title = "Looking for the headset";
      sub = "No headset with QuestLHSync's lhsyncd answers on the network. Is it awake and on the same Wi-Fi?";
      color = col::amber;
      break;
    case QLHS_CONNECTING: title = "Connecting"; sub = "Found the headset, opening the camera stream."; color = col::amber; break;
    case QLHS_NO_CAMERAS:
      title = "No camera frames";
      sub = "Connected, but the tracking cameras send nothing. Put the headset on (or wake it) and check lhsyncd.";
      color = col::red;
      break;
    case QLHS_NO_STATIONS:
      title = "Waiting for base stations";
      sub = "SteamVR shows base stations only while a lighthouse device (tracker, controller) is on. Turn one on.";
      color = col::amber;
      break;
    case QLHS_ACQUIRING:
      title = "Finding the base stations";
      sub = s.head_still == 2 ? "SteamVR isn't getting your head's motion. Is SteamVR's view in the headset, not a desktop view?"
            : s.head_still   ? "The headset isn't moving, so its camera frames wait. Put it on and look around the room."
                             : "Look around the room so the cameras catch both base stations' flashes.";
      color = col::amber;
      break;
    case QLHS_LOCKED:
      title = s.paused ? "Locked, corrections paused" : "Locked";
      sub = s.paused ? "Lighthouse devices stay where they are until you resume."
                     : "Lighthouse devices follow the headset's own tracking.";
      color = s.paused ? col::amber : col::green;
      break;
    default: title = "Starting"; sub = ""; color = col::grey;
  }
}

static void Draw(Canvas &cv, Page &pg, const QlhsStatus &s, bool stale) {
  Painter p(cv);
  Face h1(40, true, false), h2(22, true, false), body(21, false, false), small(17, false, false),
      label(16, true, false), big(28, true, false), mono(17, false, true);
  p.Rect(0, 0, W, H, col::bg);

  // header
  int tw = p.Text(48, 34, "QuestLHSync", h1, col::text);
  p.Text(48 + tw + 14, 50, "by CreoleVR", h2, col::faint);
  p.Text(50, 88, "Lighthouse tracking aligned to your headset, from its own cameras", small, col::dim);
  std::string title, sub;
  uint32_t sc;
  StateText(s, stale, title, sub, sc);
  {
    Face pill(22, true, false);
    int tw = p.TextWidth(title, pill), pw = tw + 64, px = W - 48 - pw;
    p.Rect(px, 40, pw, 48, col::card2, 24);
    p.Dot(px + 26, 64, 7, sc);
    p.Text(px + 44, 50, title, pill, col::text);
  }

  // status line
  p.Rect(48, 124, W - 96, 52, col::card, 12);
  p.Rect(48, 124, 6, 52, sc, 3);
  p.Text(70, 137, sub, body, col::text, 0, W - 140);

  // cards
  int top = 196, ch = 300, gap = 20, cw = (W - 96 - 2 * gap) / 3;
  int x1 = 48, x2 = x1 + cw + gap, x3 = x2 + cw + gap;
  for (int x : {x1, x2, x3}) p.Rect(x, top, cw, ch, col::card, 14);

  auto row = [&](int x, int y, const char *k, const std::string &v, uint32_t vc = col::text) {
    p.Text(x + 22, y, k, small, col::dim);
    p.Text(x + cw - 22, y, v, small, vc, 2, cw - 150);
  };

  // headset card
  p.Text(x1 + 22, top + 18, "HEADSET", label, col::faint);
  p.Text(x1 + 22, top + 44, s.headset[0] ? s.headset : "—", big, col::text, 0, cw - 44);
  row(x1, top + 100, "Address", s.headset_addr[0] ? s.headset_addr : "—");
  row(x1, top + 134, "Cameras", s.cam_fps > 0.5 ? Fmt("%.0f frames/s", s.cam_fps) : "—",
      s.cam_fps > 0.5 || s.state < QLHS_NO_CAMERAS ? col::text : col::red);
  row(x1, top + 168, "Round trip", s.rtt_ms > 0 ? Fmt("%.1f ms", s.rtt_ms) : "—");
  row(x1, top + 202, "Streamer", s.hmd_system[0] ? s.hmd_system : "—");
  row(x1, top + 236, "Pose timing",
      s.headset_addr[0] ? Fmt("%.1f ms %s", s.expo_ms, s.expo_learned ? "(learned)" : "(learning)") : "—",
      s.expo_learned || !s.headset_addr[0] ? col::text : col::amber);
  row(x1, top + 270, "Bright spots", s.cam_fps > 0.5 ? Fmt("%.0f/s, %.0f/s used", s.spot_rate, s.sight_rate) : "—",
      s.state == QLHS_ACQUIRING && s.sight_rate < 0.5 ? col::amber : col::text);

  // base stations card
  bool has = s.locked || s.nfit > 0 || s.yaw_deg != 0;  // an alignment: sightings belong to a station
  p.Text(x2 + 22, top + 18, "BASE STATIONS", label, col::faint);
  if (s.nst == 0) {
    p.Text(x2 + 22, top + 52, "None in SteamVR yet", body, col::dim);
    p.Text(x2 + 22, top + 84, "They show up while a tracker or", small, col::faint);
    p.Text(x2 + 22, top + 108, "controller is switched on.", small, col::faint);
  }
  for (int i = 0; i < std::min(s.nst, 4); i++) {
    const QlhsStation &st = s.st[i];
    int y = top + 50 + i * 60;
    bool fresh = st.last_seen >= 0 && st.last_seen < 15;
    p.Dot(x2 + 30, y + 15, 6, fresh ? col::green : st.last_seen >= 0 ? col::amber : col::faint);
    p.Text(x2 + 46, y, st.serial, body, col::text, 0, cw - 150);
    std::string role = st.anchor ? "anchor" : st.measured ? "measured" : "";
    if (!role.empty()) p.Text(x2 + cw - 22, y + 3, role, small, col::blue, 2);
    std::string info = "seen " + Ago(st.last_seen);
    if (has) info += Fmt("  ·  %d sightings", st.support);
    if (st.dist > 0) info += Fmt("  ·  %.1f m", st.dist);
    p.Text(x2 + 46, y + 28, info, small, col::dim, 0, cw - 68);
  }

  // alignment card
  p.Text(x3 + 22, top + 18, "ALIGNMENT", label, col::faint);
  p.Text(x3 + 22, top + 44, has ? Fmt("%.2f°", s.med_deg >= 0 ? s.med_deg : 0.0) : "—", big,
         s.med_deg >= 0 && s.med_deg < 0.3 ? col::green : col::text);
  if (has) p.Text(x3 + 22 + 110, top + 56, "median sighting error", small, col::dim);
  row(x3, top + 100, "Yaw", has ? Fmt("%+.2f°", s.yaw_deg) : "—");
  row(x3, top + 134, "Offset", has ? Fmt("%.2f, %.2f, %.2f m", s.t[0], s.t[1], s.t[2]) : "—");
  row(x3, top + 168, "Sightings used", has ? Fmt("%d", s.nfit) : "—");
  row(x3, top + 202, "Since acquired", s.locked_for >= 0 ? Dur(s.locked_for) : "—");
  row(x3, top + 236, "Settling", s.lag_cm > 0.05 ? Fmt("%.1f cm to go", s.lag_cm) : has ? "done" : "—");

  // log
  int ly = top + ch + 20, lh = 150;
  p.Rect(48, ly, W - 96, lh, col::card, 14);
  p.Text(70, ly + 16, "LOG", label, col::faint);
  uint32_t n = s.nlog;
  int shown = 0;
  for (uint32_t i = 0; i < 5 && i < n; i++) {
    uint32_t k = n - 1 - i;
    p.Text(70, ly + 44 + 20 * i, s.log[k % 8], mono, i == 0 ? col::text : col::dim, 0, W - 150);
    shown++;
  }
  if (!shown) p.Text(70, ly + 44, "—", mono, col::dim);

  // buttons
  pg.buttons.clear();
  int by = H - 66, bh = 46;
  pg.buttons.push_back({48, by, 240, bh, s.paused ? QLHS_CMD_RESUME : QLHS_CMD_PAUSE,
                        s.paused ? "Resume corrections" : "Pause corrections", s.paused != 0});
  pg.buttons.push_back({304, by, 210, bh, s.recording ? QLHS_CMD_RECORD_OFF : QLHS_CMD_RECORD_ON,
                        s.recording ? "Stop recording" : "Record session", false});
  pg.buttons.push_back({530, by, 240, bh, QLHS_CMD_RECALIBRATE, "Force recalibrate", false});
  for (size_t i = 0; i < pg.buttons.size(); i++) {
    auto &b = pg.buttons[i];
    bool hov = (int)i == pg.hover;
    uint32_t fill = b.primary ? col::blue : hov ? col::line : col::card2;
    p.Rect(b.x, b.y, b.w, b.h, fill, 10);
    if (b.cmd == QLHS_CMD_RECORD_OFF) p.Dot(b.x + 26, b.y + bh / 2, 6, col::red);
    p.Text(b.x + b.w / 2 + (b.cmd == QLHS_CMD_RECORD_OFF ? 10 : 0), b.y + 11, b.label, h2, col::text, 1);
  }
  p.Text(W - 48, by + 14, "Settings: steamvr.vrsettings → driver_questlhsync", small, col::faint, 2);
}

// 2x2 box filter + BGRX -> RGBA (alpha 255)
static void Downsample(const Canvas &big, std::vector<uint8_t> &rgba) {
  rgba.resize((size_t)W * H * 4);
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++) {
      unsigned r = 0, g = 0, b = 0;
      for (int dy = 0; dy < SS; dy++)
        for (int dx = 0; dx < SS; dx++) {
          uint32_t v = big.px[(size_t)(y * SS + dy) * big.stride + x * SS + dx];
          r += (v >> 16) & 255; g += (v >> 8) & 255; b += v & 255;
        }
      uint8_t *o = &rgba[((size_t)y * W + x) * 4];
      o[0] = (uint8_t)(r / (SS * SS)); o[1] = (uint8_t)(g / (SS * SS)); o[2] = (uint8_t)(b / (SS * SS)); o[3] = 255;
    }
}

// dashboard thumbnail: a base station's laser fan reaching a headset
static void DrawIcon(std::vector<uint8_t> &rgba, int N) {
  Canvas cv(N * SS, N * SS);
  Painter p(cv);
  auto S = [&](int v) { return v * N / 256; };
  p.Rect(0, 0, N, N, col::bg);
  p.Rect(S(16), S(16), S(224), S(224), col::card2, S(48));
  p.Rect(S(54), S(66), S(70), S(70), col::text, S(18));      // base station
  p.Dot(S(89), S(101), S(20), col::bg);
  p.Dot(S(89), S(101), S(10), col::blue);
  p.Line(S(118), S(112), S(170), S(140), col::blue, S(8));   // laser lines
  p.Line(S(118), S(126), S(170), S(158), col::blue, S(8));
  p.Line(S(118), S(140), S(170), S(176), col::blue, S(8));
  p.Rect(S(140), S(150), S(86), S(52), col::green, S(20));   // headset visor
  p.Dot(S(166), S(176), S(9), col::bg);
  p.Dot(S(200), S(176), S(9), col::bg);
  rgba.resize((size_t)N * N * 4);
  for (int y = 0; y < N; y++)
    for (int x = 0; x < N; x++) {
      unsigned r = 0, g = 0, b = 0;
      for (int dy = 0; dy < SS; dy++)
        for (int dx = 0; dx < SS; dx++) {
          uint32_t v = cv.px[(size_t)(y * SS + dy) * cv.stride + x * SS + dx];
          r += (v >> 16) & 255; g += (v >> 8) & 255; b += v & 255;
        }
      uint8_t *o = &rgba[((size_t)y * N + x) * 4];
      o[0] = (uint8_t)(r / 4); o[1] = (uint8_t)(g / 4); o[2] = (uint8_t)(b / 4); o[3] = 255;
    }
}

// ---------------------------------------------------------------- PNG (stored deflate) for --preview
static uint32_t Crc(const uint8_t *d, size_t n, uint32_t c = 0xFFFFFFFFu) {
  for (size_t i = 0; i < n; i++) {
    c ^= d[i];
    for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
  }
  return c;
}

static bool WritePng(const char *path, const std::vector<uint8_t> &rgba, int w, int h) {
  std::vector<uint8_t> raw;
  for (int y = 0; y < h; y++) {
    raw.push_back(0);
    raw.insert(raw.end(), rgba.begin() + (size_t)y * w * 4, rgba.begin() + (size_t)(y + 1) * w * 4);
  }
  std::vector<uint8_t> z = {0x78, 0x01};
  for (size_t o = 0; o < raw.size(); o += 65535) {
    size_t n = std::min<size_t>(65535, raw.size() - o);
    z.push_back((uint8_t)(o + n == raw.size()));
    z.push_back((uint8_t)(n & 255)); z.push_back((uint8_t)(n >> 8)); z.push_back((uint8_t)(~n & 255)); z.push_back((uint8_t)((~n >> 8) & 255));
    z.insert(z.end(), raw.begin() + o, raw.begin() + o + n);
  }
  uint32_t a = 1, b = 0;
  for (uint8_t v : raw) { a = (a + v) % 65521; b = (b + a) % 65521; }
  uint32_t ad = (b << 16) | a;
  for (int i = 3; i >= 0; i--) z.push_back((ad >> (8 * i)) & 255);
  FILE *f = fopen(path, "wb");
  if (!f) return false;
  auto be = [&](uint32_t v) { uint8_t q[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v}; fwrite(q, 1, 4, f); };
  auto chunk = [&](const char *t, const std::vector<uint8_t> &d) {
    be((uint32_t)d.size());
    std::vector<uint8_t> td(t, t + 4);
    td.insert(td.end(), d.begin(), d.end());
    fwrite(td.data(), 1, td.size(), f);
    be(Crc(td.data(), td.size()) ^ 0xFFFFFFFFu);
  };
  const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
  fwrite(sig, 1, 8, f);
  std::vector<uint8_t> ih = {(uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
                             (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h, 8, 6, 0, 0, 0};
  chunk("IHDR", ih);
  chunk("IDAT", z);
  chunk("IEND", {});
  fclose(f);
  return true;
}

static QlhsStatus Sample(const char *kind) {
  QlhsStatus s{};
  s.magic = QLHS_MAGIC;
  s.version = QLHS_VERSION;
  strcpy(s.hmd, "Quest Pro (CreoleCast)");
  strcpy(s.hmd_system, "CreoleCast");
  strcpy(s.headset, "Quest Pro");
  strcpy(s.headset_addr, "192.168.1.50:47280");
  s.cam_fps = 75;
  s.spot_rate = 41;
  s.sight_rate = 38;
  s.rtt_ms = 4.2;
  s.expo_ms = 15.3;
  s.expo_learned = 1;
  s.nst = 2;
  strcpy(s.st[0].serial, "LHB-1A2B3C4D");
  s.st[0].anchor = 1; s.st[0].support = 432; s.st[0].last_seen = 0.4; s.st[0].dist = 3.4;
  strcpy(s.st[1].serial, "LHB-5E6F7A8B");
  s.st[1].measured = 1; s.st[1].support = 337; s.st[1].last_seen = 6.2; s.st[1].dist = 2.1;
  s.state = QLHS_LOCKED;
  s.locked = 1; s.cond = 1;
  s.yaw_deg = -5.76; s.t[0] = -1.071; s.t[1] = 2.124; s.t[2] = 2.432;
  s.med_deg = 0.14; s.nfit = 788; s.locked_for = 754; s.lag_cm = 0.3;
  const char *logs[] = {"04:53:10  seeded from saved stations: yaw -5.765 t [-1.0713, 2.1258, 2.4309] miss 0.0 cm",
                        "04:53:12  Quest Pro at 192.168.1.50: connected",
                        "04:53:12  camera calibration: online",
                        "04:53:41  timing for creolecast: 15.3 ms (best fit 15.3 ms on 212 fast-head sightings)",
                        "04:55:02  lighthouse frame: SteamVR's is 0.75 deg from the reference"};
  for (auto l : logs) { strcpy(s.log[s.nlog % 8], l); s.nlog++; }
  if (!strcmp(kind, "still")) { s.head_still = 1; s.sight_rate = 0; s.spot_rate = 12; kind = "acquiring"; }
  if (!strcmp(kind, "frozen")) { s.head_still = 2; s.sight_rate = 0; s.spot_rate = 12; kind = "acquiring"; }
  if (!strcmp(kind, "acquiring")) { s.state = QLHS_ACQUIRING; s.locked = 0; s.med_deg = -1; s.nfit = 0; s.yaw_deg = 0; s.locked_for = -1; s.st[1].last_seen = -1; s.st[1].support = 0; s.expo_learned = 0; s.expo_ms = 15; }
  if (!strcmp(kind, "searching")) { s.state = QLHS_SEARCHING; s.headset_addr[0] = 0; s.cam_fps = 0; s.rtt_ms = 0; s.locked = 0; s.nfit = 0; s.med_deg = -1; s.yaw_deg = 0; s.locked_for = -1; }
  if (!strcmp(kind, "nohmd")) { s.state = QLHS_NO_HMD; strcpy(s.hmd, "PlayStation VR2"); }
  if (!strcmp(kind, "paused")) s.paused = 1;
  return s;
}

// ---------------------------------------------------------------- the driver's status, in shared memory
static QlhsStatus *g_shm;

#ifdef _WIN32
static bool ReadStatus(QlhsStatus &out) {
  if (!g_shm) {
    HANDLE m = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, QLHS_SHM_NAME);
    if (!m) return false;
    g_shm = (QlhsStatus *)MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(QlhsStatus));
    if (!g_shm) return false;
  }
  for (int i = 0; i < 100; i++) {
    int32_t s = g_shm->seq;
    if (s & 1) { Sleep(0); continue; }
    MemoryBarrier();
    memcpy(&out, (const void *)g_shm, sizeof out);
    MemoryBarrier();
    if (g_shm->seq == s) return out.magic == QLHS_MAGIC && out.version == QLHS_VERSION;
  }
  return false;
}

static void SendCmd(int cmd) {
  if (!g_shm) return;
  g_shm->cmd = cmd;
  MemoryBarrier();
  InterlockedIncrement((volatile LONG *)&g_shm->cmd_seq);
}
#else
static bool ReadStatus(QlhsStatus &out) {
  if (!g_shm) {
    char name[64];
    snprintf(name, sizeof name, QLHS_SHM_NAME_FMT, (int)getuid());
    int fd = shm_open(name, O_RDWR | O_CLOEXEC, 0);
    if (fd < 0) return false;
    void *p = mmap(nullptr, sizeof(QlhsStatus), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);  // the mapping keeps it
    if (p == MAP_FAILED) return false;
    g_shm = (QlhsStatus *)p;
  }
  for (int i = 0; i < 100; i++) {
    int32_t s = g_shm->seq;
    if (s & 1) { std::this_thread::yield(); continue; }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    memcpy(&out, (const void *)g_shm, sizeof out);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (g_shm->seq == s) return out.magic == QLHS_MAGIC && out.version == QLHS_VERSION;
  }
  return false;
}

static void SendCmd(int cmd) {
  if (!g_shm) return;
  g_shm->cmd = cmd;
  __atomic_add_fetch(&g_shm->cmd_seq, 1, __ATOMIC_SEQ_CST);
}
#endif

// ---------------------------------------------------------------- the page's state, and where its buttons are
static Page *g_pg;
static bool g_dirty = true, g_ui = false;  // g_ui: hover/click, redraw now
static int g_down = -1;

static int HitAt(float mx, float my) {
  for (size_t i = 0; i < g_pg->buttons.size(); i++) {
    auto &b = g_pg->buttons[i];
    if (mx >= b.x && mx < b.x + b.w && my >= b.y && my < b.y + b.h) return (int)i;
  }
  return -1;
}

#ifdef _WIN32
// ---------------------------------------------------------------- desktop window: the same page, scaled to fit
static Canvas *g_page;

static int WinHit(HWND h, LPARAM l) {
  RECT r;
  GetClientRect(h, &r);
  if (r.right <= 0 || r.bottom <= 0) return -1;
  return HitAt((float)(short)LOWORD(l) * W / r.right, (float)(short)HIWORD(l) * H / r.bottom);
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  switch (m) {
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(h, &ps);
      RECT r;
      GetClientRect(h, &r);
      SetStretchBltMode(dc, HALFTONE);
      SetBrushOrgEx(dc, 0, 0, nullptr);
      StretchBlt(dc, 0, 0, r.right, r.bottom, g_page->dc, 0, 0, g_page->w, g_page->h, SRCCOPY);
      EndPaint(h, &ps);
      return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SIZING: {  // keep the page's shape
      RECT wr, cr, *r = (RECT *)l;
      GetWindowRect(h, &wr);
      GetClientRect(h, &cr);
      int fw = (wr.right - wr.left) - cr.right, fh = (wr.bottom - wr.top) - cr.bottom;
      int cw = r->right - r->left - fw, chh = r->bottom - r->top - fh;
      if (w == WMSZ_TOP || w == WMSZ_BOTTOM) cw = chh * W / H;
      else chh = cw * H / W;
      if (w == WMSZ_TOP || w == WMSZ_TOPLEFT || w == WMSZ_TOPRIGHT) r->top = r->bottom - chh - fh;
      else r->bottom = r->top + chh + fh;
      if (w == WMSZ_LEFT || w == WMSZ_TOPLEFT || w == WMSZ_BOTTOMLEFT) r->left = r->right - cw - fw;
      else r->right = r->left + cw + fw;
      return TRUE;
    }
    case WM_SIZE: InvalidateRect(h, nullptr, FALSE); return 0;
    case WM_DPICHANGED: {
      RECT *r = (RECT *)l;
      SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
      return 0;
    }
    case WM_MOUSEMOVE: {
      TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0};
      TrackMouseEvent(&t);
      int hit = WinHit(h, l);
      if (hit != g_pg->hover) { g_pg->hover = hit; g_ui = true; }
      SetCursor(LoadCursor(nullptr, hit >= 0 ? IDC_HAND : IDC_ARROW));
      return 0;
    }
    case WM_MOUSELEAVE:
      if (g_pg->hover >= 0) { g_pg->hover = -1; g_ui = true; }
      return 0;
    case WM_SETCURSOR:
      if (LOWORD(l) == HTCLIENT) return TRUE;  // WM_MOUSEMOVE sets it
      break;
    case WM_LBUTTONDOWN: g_down = WinHit(h, l); SetCapture(h); return 0;
    case WM_LBUTTONUP: {
      ReleaseCapture();
      int hit = WinHit(h, l);
      if (hit >= 0 && hit == g_down) { SendCmd(g_pg->buttons[hit].cmd); g_ui = true; }
      g_down = -1;
      return 0;
    }
    case WM_CLOSE: ShowWindow(h, SW_HIDE); return 0;  // the dashboard page stays; the window is back next SteamVR start
  }
  return DefWindowProcW(h, m, w, l);
}

static HICON MakeIcon(int n) {
  std::vector<uint8_t> rgba;
  DrawIcon(rgba, n);
  std::vector<uint32_t> bgra((size_t)n * n);
  for (size_t i = 0; i < bgra.size(); i++)
    bgra[i] = 0xFF000000u | (rgba[i * 4] << 16) | (rgba[i * 4 + 1] << 8) | rgba[i * 4 + 2];
  std::vector<uint8_t> mask((size_t)((n + 15) / 16) * 2 * n, 0);
  ICONINFO ii{TRUE, 0, 0, CreateBitmap(n, n, 1, 1, mask.data()), CreateBitmap(n, n, 1, 32, bgra.data())};
  HICON ic = CreateIconIndirect(&ii);
  DeleteObject(ii.hbmMask);
  DeleteObject(ii.hbmColor);
  return ic;
}

static HWND MakeWindow(HINSTANCE inst) {
  WNDCLASSEXW wc{sizeof wc};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
  wc.hIcon = MakeIcon(64);
  wc.hIconSm = MakeIcon(32);
  wc.lpszClassName = L"QuestLHSyncWindow";
  RegisterClassExW(&wc);
  UINT dpi = GetDpiForSystem();
  RECT r{0, 0, MulDiv(W * 3 / 4, dpi, 96), MulDiv(H * 3 / 4, dpi, 96)};
  AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
  HWND h = CreateWindowExW(0, wc.lpszClassName, L"QuestLHSync by CreoleVR", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                           CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
  if (h) ShowWindow(h, SW_SHOWNOACTIVATE);  // SteamVR may be starting under a game: don't take the focus
  return h;
}

// ---------------------------------------------------------------- SteamVR dashboard page
struct Dash {
  vr::VROverlayHandle_t main = vr::k_ulOverlayHandleInvalid, thumb = vr::k_ulOverlayHandleInvalid;
  // the page goes up as a D3D11 texture, two of them in turn: SetOverlayRaw makes a new texture on every call and
  // the page blinks while SteamVR swaps it in
  ID3D11Device *dev = nullptr;
  ID3D11DeviceContext *ctx = nullptr;
  ID3D11Texture2D *tex[2] = {};
  int flip = 0;

  bool Start() {
    if (vr::VROverlay()->CreateDashboardOverlay("questlhsync.dashboard", "QuestLHSync", &main, &thumb) !=
        vr::VROverlayError_None)
      return false;
    vr::VROverlay()->SetOverlayWidthInMeters(main, 2.4f);
    vr::VROverlay()->SetOverlayInputMethod(main, vr::VROverlayInputMethod_Mouse);
    vr::HmdVector2_t scale{(float)W, (float)H};
    vr::VROverlay()->SetOverlayMouseScale(main, &scale);
    std::vector<uint8_t> icon;
    DrawIcon(icon, 256);
    vr::VROverlay()->SetOverlayRaw(thumb, icon.data(), 256, 256, 4);
    int32_t adapter = -1;
    vr::VRSystem()->GetDXGIOutputInfo(&adapter);
    IDXGIFactory1 *fac = nullptr;
    IDXGIAdapter1 *ad = nullptr;
    if (adapter >= 0 && SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&fac))) fac->EnumAdapters1(adapter, &ad);
    D3D11CreateDevice(ad, ad ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                      D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (ad) ad->Release();
    if (fac) fac->Release();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W;
    td.Height = H;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    for (auto &t : tex)
      if (dev) dev->CreateTexture2D(&td, nullptr, &t);
    return true;
  }
  void Show(std::vector<uint8_t> &rgba) {
    if (tex[0] && tex[1]) {
      ID3D11Texture2D *t = tex[flip ^= 1];
      ctx->UpdateSubresource(t, 0, nullptr, rgba.data(), W * 4, 0);
      ctx->Flush();
      vr::Texture_t vt{t, vr::TextureType_DirectX, vr::ColorSpace_Gamma};
      vr::VROverlay()->SetOverlayTexture(main, &vt);
    } else {
      vr::VROverlay()->SetOverlayRaw(main, rgba.data(), W, H, 4);
    }
  }
  ~Dash() {
    for (auto t : tex)
      if (t) t->Release();
    if (ctx) ctx->Release();
    if (dev) dev->Release();
  }
};

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
  int argc = 0;
  LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (argc >= 3 && !wcscmp(argv[1], L"--preview")) {
    char path[MAX_PATH], kind[32] = "locked";
    WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, path, sizeof path, nullptr, nullptr);
    if (argc >= 4) WideCharToMultiByte(CP_UTF8, 0, argv[3], -1, kind, sizeof kind, nullptr, nullptr);
    Canvas big(W * SS, H * SS);
    Page pg;
    std::vector<uint8_t> rgba;
    if (!strcmp(kind, "icon")) {
      DrawIcon(rgba, 256);
      return WritePng(path, rgba, 256, 256) ? 0 : 1;
    }
    Draw(big, pg, Sample(kind), !strcmp(kind, "stale"));
    Downsample(big, rgba);
    return WritePng(path, rgba, W, H) ? 0 : 1;
  }

  HANDLE mutex = CreateMutexW(nullptr, TRUE, QLHS_OVERLAY_MUTEX);
  if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  // The driver starts us while SteamVR is still coming up, maybe with no headset yet (it can connect much later).
  // We live as long as vrserver runs; the dashboard page joins once the driver reports a headset (VR_Init without
  // one is refused, and would start SteamVR if it weren't running).
  auto server_up = [] {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return true;
    PROCESSENTRY32W pe{sizeof pe};
    bool up = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && !up; ok = Process32NextW(snap, &pe))
      up = !_wcsicmp(pe.szExeFile, L"vrserver.exe");
    CloseHandle(snap);
    return up;
  };

  Canvas big(W * SS, H * SS);
  Page pg;
  g_page = &big;
  g_pg = &pg;
  QlhsStatus st{}, prev{};
  ReadStatus(st);
  Draw(big, pg, st, false);
  HWND win = MakeWindow(inst);
  Dash dash;
  bool vr_up = false, quit = false;
  std::vector<uint8_t> rgba;
  double last_upd = 0;
  DWORD last_change = GetTickCount(), last_draw = 0, next_try = 0, last_check = 0;
  int down = -1;
  while (!quit) {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    DWORD now = GetTickCount();
    if (now - last_check >= 1000) {  // also when vrserver crashed or was killed, with no Quit sent
      last_check = now;
      if (!server_up()) {
        vr_up = false;  // nothing left to shut down
        break;
      }
    }
    bool have = ReadStatus(st);
    if (!have) memset(&st, 0, sizeof st);
    if (st.state == QLHS_WIRED) break;  // a wired headset: nothing to show, and no dashboard page to join
    if (!vr_up && have && st.hmd[0] && now >= next_try) {
      vr::EVRInitError err = vr::VRInitError_None;
      vr::VR_Init(&err, vr::VRApplication_Overlay);
      if (err == vr::VRInitError_None && dash.Start()) vr_up = true;
      else {
        if (err == vr::VRInitError_None) vr::VR_Shutdown();
        next_try = now + 5000;
      }
    }
    if (vr_up) {
      vr::VREvent_t ev;
      while (vr::VRSystem()->PollNextEvent(&ev, sizeof ev))
        if (ev.eventType == vr::VREvent_Quit) {
          vr::VRSystem()->AcknowledgeQuit_Exiting();
          quit = true;
        }
      while (vr::VROverlay()->PollNextOverlayEvent(dash.main, &ev, sizeof ev)) {
        float mx = ev.data.mouse.x, my = H - ev.data.mouse.y;  // overlay mouse y is from the bottom
        switch (ev.eventType) {
          case vr::VREvent_MouseMove: {
            int h = HitAt(mx, my);
            if (h != pg.hover) { pg.hover = h; g_ui = true; }
            break;
          }
          case vr::VREvent_MouseButtonDown: down = HitAt(mx, my); break;
          case vr::VREvent_MouseButtonUp: {
            int h = HitAt(mx, my);
            if (h >= 0 && h == down) { SendCmd(pg.buttons[h].cmd); g_ui = true; }
            down = -1;
            break;
          }
          case vr::VREvent_OverlayShown: g_dirty = true; break;
        }
      }
      if (quit) break;
    }
    if (st.updated != last_upd) { last_upd = st.updated; last_change = now; }
    bool stale = !have || now - last_change > 3000;
    if (memcmp(&st, &prev, sizeof st)) { prev = st; g_dirty = true; }
    bool win_vis = win && IsWindowVisible(win) && !IsIconic(win);
    bool dash_vis = vr_up && vr::VROverlay()->IsOverlayVisible(dash.main);
    if ((win_vis || dash_vis) && (g_ui || ((g_dirty || now - last_draw > 1000) && now - last_draw >= 200))) {
      Draw(big, pg, st, stale);
      if (win_vis) InvalidateRect(win, nullptr, FALSE);
      if (dash_vis) {
        Downsample(big, rgba);
        dash.Show(rgba);
      }
      last_draw = now;
      g_dirty = g_ui = false;
    }
    MsgWaitForMultipleObjects(0, nullptr, FALSE, 30, QS_ALLINPUT);
  }
  if (vr_up) vr::VR_Shutdown();
  if (win) DestroyWindow(win);
  ReleaseMutex(mutex);
  return 0;
}

#else
// ---------------------------------------------------------------- Linux: an X11 window with the same page
static uint64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// vrserver running, as the process scan does on Windows
static bool ServerUp() {
  DIR *d = opendir("/proc");
  if (!d) return true;
  bool up = false;
  while (dirent *e = readdir(d)) {
    if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
    char p[300], name[32];
    snprintf(p, sizeof p, "/proc/%s/comm", e->d_name);
    if (FILE *f = fopen(p, "r")) {
      if (fgets(name, sizeof name, f) && !strcmp(name, "vrserver\n")) up = true;
      fclose(f);
    }
    if (up) break;
  }
  closedir(d);
  return up;
}

struct XWin {
  Display *dpy = nullptr;
  Window w = 0;
  cairo_surface_t *xs = nullptr;
  cairo_t *cr = nullptr;
  Atom del = 0;
  Cursor hand = 0, arrow = 0;
  int cw = 0, ch = 0;
  bool mapped = false;

  bool Open() {
    dpy = XOpenDisplay(nullptr);
    if (!dpy) return false;
    int s = DefaultScreen(dpy);
    XSetWindowAttributes wa{};
    wa.event_mask = ExposureMask | StructureNotifyMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask;
    w = XCreateWindow(dpy, RootWindow(dpy, s), 0, 0, W * 3 / 4, H * 3 / 4, 0, DefaultDepth(dpy, s), InputOutput,
                      DefaultVisual(dpy, s), CWEventMask, &wa);
    XStoreName(dpy, w, "QuestLHSync by CreoleVR");
    del = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(dpy, w, &del, 1);
    XSizeHints *sh = XAllocSizeHints();
    sh->flags = PMinSize;
    sh->min_width = W / 4;
    sh->min_height = H / 4;
    XSetWMNormalHints(dpy, w, sh);
    XFree(sh);
    Icon();
    hand = XCreateFontCursor(dpy, XC_hand2);
    arrow = XCreateFontCursor(dpy, XC_left_ptr);
    xs = cairo_xlib_surface_create(dpy, w, DefaultVisual(dpy, s), W * 3 / 4, H * 3 / 4);
    cr = cairo_create(xs);
    XMapWindow(dpy, w);
    mapped = true;
    return true;
  }

  // the taskbar icon: the dashboard thumbnail's drawing
  void Icon() {
    std::vector<uint8_t> rgba;
    DrawIcon(rgba, 64);
    std::vector<uint32_t> px{64, 64};
    for (size_t i = 0; i < 64 * 64; i++)
      px.push_back(0xFF000000u | ((uint32_t)rgba[i * 4] << 16) | ((uint32_t)rgba[i * 4 + 1] << 8) | rgba[i * 4 + 2]);
    XChangeProperty(dpy, w, XInternAtom(dpy, "_NET_WM_ICON", False), XA_CARDINAL, 32, PropModeReplace,
                    (const unsigned char *)px.data(), (int)px.size());
  }

  void Events() {
    while (XPending(dpy)) {
      XEvent ev;
      XNextEvent(dpy, &ev);
      switch (ev.type) {
        case Expose: g_dirty = true; break;
        case ConfigureNotify:
          cw = ev.xconfigure.width;
          ch = ev.xconfigure.height;
          cairo_xlib_surface_set_size(xs, cw, ch);
          g_dirty = true;
          break;
        case ClientMessage:
          if ((Atom)ev.xclient.data.l[0] == del) {  // close: the window hides, the app stays for the next session
            XUnmapWindow(dpy, w);
            mapped = false;
          }
          break;
        case MotionNotify: {
          int hit = Hit(ev.xmotion.x, ev.xmotion.y);
          if (hit != g_pg->hover) { g_pg->hover = hit; g_ui = true; }
          XDefineCursor(dpy, w, hit >= 0 ? hand : arrow);
          break;
        }
        case ButtonPress: g_down = Hit(ev.xbutton.x, ev.xbutton.y); break;
        case ButtonRelease: {
          int hit = Hit(ev.xbutton.x, ev.xbutton.y);
          if (hit >= 0 && hit == g_down) { SendCmd(g_pg->buttons[hit].cmd); g_ui = true; }
          g_down = -1;
          break;
        }
      }
    }
  }

  // window coordinates to page coordinates: the page is letterboxed into the window
  int Hit(int mx, int my) {
    if (cw <= 0 || ch <= 0) return -1;
    double s = std::min(cw / (double)W, ch / (double)H);
    return HitAt((mx - (cw - W * s) / 2) / s, (my - (ch - H * s) / 2) / s);
  }

  void Paint(const std::vector<uint8_t> &rgba) {
    if (!mapped) return;
    XWindowAttributes wa;  // the size, whether or not a ConfigureNotify arrived (a WM-less server sends none)
    if (XGetWindowAttributes(dpy, w, &wa) && (wa.width != cw || wa.height != ch)) {
      cw = wa.width;
      ch = wa.height;
      cairo_xlib_surface_set_size(xs, cw, ch);
    }
    if (cw <= 0 || ch <= 0) return;
    std::vector<uint32_t> argb((size_t)W * H);  // cairo wants ARGB words, the downsample gives bytes
    for (size_t i = 0; i < argb.size(); i++)
      argb[i] = 0xFF000000u | ((uint32_t)rgba[i * 4] << 16) | ((uint32_t)rgba[i * 4 + 1] << 8) | rgba[i * 4 + 2];
    cairo_surface_t *src =
        cairo_image_surface_create_for_data((unsigned char *)argb.data(), CAIRO_FORMAT_ARGB32, W, H, W * 4);
    cairo_set_source_rgba(cr, ((col::bg >> 16) & 255) / 255.0, ((col::bg >> 8) & 255) / 255.0, (col::bg & 255) / 255.0, 1);
    cairo_paint(cr);
    double s = std::min(cw / (double)W, ch / (double)H);
    cairo_save(cr);
    cairo_translate(cr, (cw - W * s) / 2, (ch - H * s) / 2);
    cairo_scale(cr, s, s);
    cairo_set_source_surface(cr, src, 0, 0);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_surface_destroy(src);
    cairo_surface_flush(xs);
    XFlush(dpy);
  }
};

int main(int argc, char **argv) {
  if (argc >= 3 && !strcmp(argv[1], "--preview")) {
    std::string path = argv[2], kind = argc >= 4 ? argv[3] : "locked";
    Canvas big(W * SS, H * SS);
    Page pg;
    std::vector<uint8_t> rgba;
    if (kind == "icon") {
      DrawIcon(rgba, 256);
      return WritePng(path.c_str(), rgba, 256, 256) ? 0 : 1;
    }
    Draw(big, pg, Sample(kind.c_str()), kind == "stale");
    Downsample(big, rgba);
    return WritePng(path.c_str(), rgba, W, H) ? 0 : 1;
  }
  char lock[192];  // one app at a time, as the mutex does on Windows
  const char *rt = getenv("XDG_RUNTIME_DIR");
  snprintf(lock, sizeof lock, "%s/questlhsync-overlay-%d.lock", rt && *rt ? rt : "/tmp", (int)getuid());
  int lf = open(lock, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
  if (lf < 0 || flock(lf, LOCK_EX | LOCK_NB) != 0) return 0;
  XWin win;
  if (!win.Open()) return 0;  // no display: nowhere to show the page
  Canvas big(W * SS, H * SS);
  Page pg;
  g_pg = &pg;
  QlhsStatus st{}, prev{};
  ReadStatus(st);
  Draw(big, pg, st, false);
  std::vector<uint8_t> rgba;
  double last_upd = 0;
  uint64_t now0 = NowMs(), last_change = now0, last_draw = 0, last_check = 0;
  while (true) {
    win.Events();
    uint64_t now = NowMs();
    if (now - last_check >= 1000) {  // also when vrserver crashed or was killed, with no Quit sent
      last_check = now;
      if (!ServerUp()) break;
    }
    bool have = ReadStatus(st);
    if (!have) memset(&st, 0, sizeof st);
    if (st.state == QLHS_WIRED) break;  // a wired headset: nothing to show
    if (st.updated != last_upd) { last_upd = st.updated; last_change = now; }
    bool stale = !have || now - last_change > 3000;
    if (memcmp(&st, &prev, sizeof st)) { prev = st; g_dirty = true; }
    if (win.mapped && (g_ui || ((g_dirty || now - last_draw > 1000) && now - last_draw >= 200))) {
      Draw(big, pg, st, stale);
      Downsample(big, rgba);
      win.Paint(rgba);
      last_draw = now;
      g_dirty = g_ui = false;
    }
    pollfd p{ConnectionNumber(win.dpy), POLLIN, 0};
    poll(&p, 1, 30);
  }
  return 0;
}
#endif
