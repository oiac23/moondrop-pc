#include "flutter_window.h"

#include <shellapi.h>

#include <algorithm>
#include <cstring>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "flutter/generated_plugin_registrant.h"
#include "resource.h"

namespace {
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kTrayId = 1;
constexpr UINT kCmdOpen = 1001;
constexpr UINT kCmdCompact = 1002;
constexpr UINT kCmdQuit = 1003;

// Tamanho do painel compacto (pixels logicos).
constexpr int kCompactWidth = 392;
constexpr int kCompactHeight = 760;
constexpr int kCompactMargin = 12;
constexpr int kCompactRadius = 26;
// UTF-8 (vindo do Dart) para UTF-16.
std::wstring Utf16(const std::string& s) {
  if (s.empty()) return std::wstring();
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(),
                                    static_cast<int>(s.size()), nullptr, 0);
  std::wstring out(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                      out.data(), n);
  return out;
}

// true quando a barra de tarefas usa o tema claro (texto do icone fica escuro).
bool TaskbarIsLight() {
  DWORD v = 0;
  DWORD size = sizeof(v);
  if (RegGetValueW(HKEY_CURRENT_USER,
                   L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                   L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &v,
                   &size) != ERROR_SUCCESS) {
    return false;
  }
  return v != 0;
}

// Desenha [percent] num icone quadrado de [size] px, com fundo transparente.
// O texto e renderizado em branco sobre preto e o brilho vira o alfa.
HICON CreateBatteryIcon(int percent, int size, bool light_taskbar) {
  const std::wstring text = std::to_wstring(percent);

  BITMAPINFO bi = {};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = size;
  bi.bmiHeader.biHeight = -size;  // de cima para baixo
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;

  HDC screen = GetDC(nullptr);
  HDC dc = CreateCompatibleDC(screen);
  ReleaseDC(nullptr, screen);
  void* bits = nullptr;
  HBITMAP color = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!color || !bits) {
    DeleteDC(dc);
    return nullptr;
  }
  HGDIOBJ old_bmp = SelectObject(dc, color);
  std::memset(bits, 0, static_cast<size_t>(size) * size * 4);

  // Maior fonte em que o numero cabe na largura do icone.
  HFONT font = nullptr;
  for (int h = size + size / 8; h >= size / 3; --h) {
    HFONT f = CreateFontW(-h, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                          ANTIALIASED_QUALITY, VARIABLE_PITCH, L"Segoe UI");
    HGDIOBJ prev = SelectObject(dc, f);
    SIZE ext = {};
    GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()),
                          &ext);
    SelectObject(dc, prev);
    if (ext.cx <= size) {
      font = f;
      break;
    }
    DeleteObject(f);
  }
  HGDIOBJ old_font = font ? SelectObject(dc, font) : nullptr;
  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, RGB(255, 255, 255));
  RECT rc = {0, 0, size, size};
  DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &rc,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
  GdiFlush();
  if (old_font) SelectObject(dc, old_font);
  if (font) DeleteObject(font);

  // Cor do texto: segue o tema da barra; vermelho com 20% ou menos.
  BYTE r, g, b;
  if (percent <= 20) {
    r = light_taskbar ? 0xC4 : 0xFF;
    g = light_taskbar ? 0x2B : 0x6B;
    b = light_taskbar ? 0x1C : 0x6B;
  } else {
    r = g = b = light_taskbar ? 0x00 : 0xFF;
  }
  auto* px = static_cast<BYTE*>(bits);
  for (int i = 0; i < size * size; ++i) {
    BYTE* p = px + i * 4;  // BGRA
    const BYTE a = std::max({p[0], p[1], p[2]});
    p[0] = b;
    p[1] = g;
    p[2] = r;
    p[3] = a;
  }
  SelectObject(dc, old_bmp);
  DeleteDC(dc);

  // Mascara monocromatica (ignorada quando o bitmap de cor tem alfa).
  std::vector<BYTE> mask_bits(static_cast<size_t>((size + 15) / 16 * 2) * size,
                              0);
  HBITMAP mask = CreateBitmap(size, size, 1, 1, mask_bits.data());

  ICONINFO ii = {};
  ii.fIcon = TRUE;
  ii.hbmColor = color;
  ii.hbmMask = mask;
  HICON icon = CreateIconIndirect(&ii);
  DeleteObject(color);
  DeleteObject(mask);
  return icon;
}
}  // namespace

FlutterWindow::FlutterWindow(const flutter::DartProject& project)
    : project_(project) {}

FlutterWindow::~FlutterWindow() {}

bool FlutterWindow::OnCreate() {
  if (!Win32Window::OnCreate()) {
    return false;
  }

  RECT frame = GetClientArea();

  // The size here must match the window dimensions to avoid unnecessary surface
  // creation / destruction in the startup path.
  flutter_controller_ = std::make_unique<flutter::FlutterViewController>(
      frame.right - frame.left, frame.bottom - frame.top, project_);
  // Ensure that basic setup of the controller was successful.
  if (!flutter_controller_->engine() || !flutter_controller_->view()) {
    return false;
  }
  RegisterPlugins(flutter_controller_->engine());
  SetChildContent(flutter_controller_->view()->GetNativeWindow());

  SetupChannel();
  taskbar_created_msg_ = RegisterWindowMessageW(L"TaskbarCreated");
  AddTrayIcon();

  flutter_controller_->engine()->SetNextFrameCallback([&]() {
    this->Show();
  });

  // Flutter can complete the first frame before the "show window" callback is
  // registered. The following call ensures a frame is pending to ensure the
  // window is shown. It is a no-op if the first frame hasn't completed yet.
  flutter_controller_->ForceRedraw();

  return true;
}

void FlutterWindow::OnDestroy() {
  RemoveTrayIcon();
  channel_ = nullptr;
  if (flutter_controller_) {
    flutter_controller_ = nullptr;
  }

  Win32Window::OnDestroy();
}

// ------------------------------------------------------------------ canal Dart
void FlutterWindow::SetupChannel() {
  channel_ = std::make_unique<flutter::MethodChannel<flutter::EncodableValue>>(
      flutter_controller_->engine()->messenger(), "moondrop/window",
      &flutter::StandardMethodCodec::GetInstance());
  channel_->SetMethodCallHandler(
      [this](const flutter::MethodCall<flutter::EncodableValue>& call,
             std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>>
                 result) {
        const std::string& method = call.method_name();
        if (method == "setTrayBattery") {
          int value = -1;
          std::string tip = "MOONDROP PC";
          if (const auto* map =
                  std::get_if<flutter::EncodableMap>(call.arguments())) {
            auto v = map->find(flutter::EncodableValue("value"));
            if (v != map->end()) {
              if (const int32_t* i = std::get_if<int32_t>(&v->second)) {
                value = *i;
              }
            }
            auto t = map->find(flutter::EncodableValue("tip"));
            if (t != map->end()) {
              if (const auto* str = std::get_if<std::string>(&t->second)) {
                tip = *str;
              }
            }
          }
          tray_battery_ = value > 100 ? 100 : value;
          tray_tip_ = Utf16(tip);
          UpdateTrayIcon();
          result->Success();
          return;
        }
        bool arg = false;
        if (const auto* a = call.arguments()) {
          if (const bool* b = std::get_if<bool>(a)) arg = *b;
        }
        const std::string& m = call.method_name();
        if (m == "setCompact") {
          SetCompact(arg);
        } else if (m == "setCloseToTray") {
          close_to_tray_ = arg;
        } else if (m == "quit") {
          Quit();
        } else {
          result->NotImplemented();
          return;
        }
        result->Success();
      });
}

void FlutterWindow::NotifyMode() {
  if (!channel_) return;
  channel_->InvokeMethod(
      "mode", std::make_unique<flutter::EncodableValue>(
                  std::string(compact_ ? "compact" : "full")));
}

void FlutterWindow::Quit() {
  quitting_ = true;
  DestroyWindow(GetHandle());
}

// --------------------------------------------------------------------- bandeja
void FlutterWindow::AddTrayIcon() {
  NOTIFYICONDATAW nid = {};
  nid.cbSize = sizeof(nid);
  nid.hWnd = GetHandle();
  nid.uID = kTrayId;
  nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
  nid.uCallbackMessage = kTrayMessage;
  nid.hIcon = CurrentTrayIcon();
  wcsncpy_s(nid.szTip, tray_tip_.c_str(), _TRUNCATE);
  tray_added_ = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
}

// Icone a mostrar agora: o numero da bateria ou o icone do app.
HICON FlutterWindow::CurrentTrayIcon() {
  HICON fresh = nullptr;
  if (tray_battery_ >= 0) {
    const UINT dpi = GetDpiForWindow(GetHandle());
    const int size = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
    fresh = CreateBatteryIcon(tray_battery_, size, TaskbarIsLight());
  }
  // O Explorer guarda a propria copia do icone, entao o anterior ja pode sair.
  if (battery_icon_) DestroyIcon(battery_icon_);
  battery_icon_ = fresh;
  if (fresh) return fresh;
  return LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP_ICON));
}

void FlutterWindow::UpdateTrayIcon() {
  if (!tray_added_) {
    AddTrayIcon();
    return;
  }
  NOTIFYICONDATAW nid = {};
  nid.cbSize = sizeof(nid);
  nid.hWnd = GetHandle();
  nid.uID = kTrayId;
  nid.uFlags = NIF_ICON | NIF_TIP;
  nid.hIcon = CurrentTrayIcon();
  wcsncpy_s(nid.szTip, tray_tip_.c_str(), _TRUNCATE);
  Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void FlutterWindow::RemoveTrayIcon() {
  if (!tray_added_) return;
  NOTIFYICONDATAW nid = {};
  nid.cbSize = sizeof(nid);
  nid.hWnd = GetHandle();
  nid.uID = kTrayId;
  Shell_NotifyIconW(NIM_DELETE, &nid);
  tray_added_ = false;
  if (battery_icon_) {
    DestroyIcon(battery_icon_);
    battery_icon_ = nullptr;
  }
}

void FlutterWindow::ShowTrayMenu() {
  HWND hwnd = GetHandle();
  HMENU menu = CreatePopupMenu();
  AppendMenuW(menu, MF_STRING, kCmdOpen, L"Abrir MOONDROP");
  AppendMenuW(menu, MF_STRING, kCmdCompact, L"Modo compacto");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kCmdQuit, L"Sair");
  POINT pt;
  GetCursorPos(&pt);
  SetForegroundWindow(hwnd);  // necessario para o menu fechar ao clicar fora
  TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd,
                 nullptr);
  PostMessageW(hwnd, WM_NULL, 0, 0);
  DestroyMenu(menu);
}

// ---------------------------------------------------------------- modo compacto
void FlutterWindow::SetCompact(bool compact) {
  HWND hwnd = GetHandle();
  if (compact == compact_ && IsWindowVisible(hwnd)) {
    if (compact) SetForegroundWindow(hwnd);
    return;
  }
  const double scale = GetDpiForWindow(hwnd) / 96.0;

  if (compact) {
    if (!compact_) GetWindowRect(hwnd, &full_rect_);
    compact_ = true;

    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int margin = static_cast<int>(kCompactMargin * scale);
    int w = static_cast<int>(kCompactWidth * scale);
    int h = static_cast<int>(kCompactHeight * scale);
    h = std::min<int>(h, (work.bottom - work.top) - 2 * margin);
    const int x = work.right - w - margin;
    const int y = work.bottom - h - margin;

    SetWindowLongPtrW(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, WS_EX_TOOLWINDOW | WS_EX_TOPMOST);
    SetWindowPos(hwnd, HWND_TOPMOST, x, y, w, h,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    const int r = static_cast<int>(kCompactRadius * scale);
    SetWindowRgn(hwnd, CreateRoundRectRgn(0, 0, w + 1, h + 1, r, r), TRUE);
    SetForegroundWindow(hwnd);
  } else {
    compact_ = false;
    SetWindowRgn(hwnd, nullptr, TRUE);
    SetWindowLongPtrW(hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, WS_EX_APPWINDOW);
    RECT r = full_rect_;
    if (r.right - r.left < 200 || r.bottom - r.top < 200) {
      r = {100, 100, 100 + static_cast<int>(1280 * scale),
           100 + static_cast<int>(720 * scale)};
    }
    SetWindowPos(hwnd, HWND_NOTOPMOST, r.left, r.top, r.right - r.left,
                 r.bottom - r.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    ShowWindow(hwnd, SW_RESTORE);
    SetForegroundWindow(hwnd);
  }
  NotifyMode();
}

void FlutterWindow::ToggleCompact() {
  HWND hwnd = GetHandle();
  if (compact_ && IsWindowVisible(hwnd)) {
    ShowWindow(hwnd, SW_HIDE);
    return;
  }
  // Se o painel acabou de sumir por perder o foco (o proprio clique no icone),
  // nao reabre na hora.
  if (compact_ && GetTickCount64() - last_hide_tick_ < 350) return;
  SetCompact(true);
}

// ------------------------------------------------------------------- mensagens
LRESULT
FlutterWindow::MessageHandler(HWND hwnd, UINT const message,
                              WPARAM const wparam,
                              LPARAM const lparam) noexcept {
  if (message == kTrayMessage) {
    if (lparam == WM_LBUTTONUP) {
      ToggleCompact();
    } else if (lparam == WM_RBUTTONUP) {
      ShowTrayMenu();
    }
    return 0;
  }
  if (taskbar_created_msg_ != 0 && message == taskbar_created_msg_) {
    tray_added_ = false;
    AddTrayIcon();  // o Explorer reiniciou
    return 0;
  }
  switch (message) {
    case WM_SETTINGCHANGE:
      // Tema claro/escuro da barra mudou: redesenha o numero na cor certa.
      if (lparam && tray_battery_ >= 0 &&
          wcscmp(reinterpret_cast<LPCWSTR>(lparam), L"ImmersiveColorSet") == 0) {
        UpdateTrayIcon();
      }
      break;
    case WM_DPICHANGED:
      if (tray_battery_ >= 0) UpdateTrayIcon();
      break;
    case WM_COMMAND:
      switch (LOWORD(wparam)) {
        case kCmdOpen:
          SetCompact(false);
          return 0;
        case kCmdCompact:
          SetCompact(true);
          return 0;
        case kCmdQuit:
          Quit();
          return 0;
      }
      break;
    case WM_ACTIVATE:
      // Painel compacto some ao clicar fora (como o popover da barra de menu).
      if (compact_ && LOWORD(wparam) == WA_INACTIVE) {
        ShowWindow(hwnd, SW_HIDE);
        last_hide_tick_ = GetTickCount64();
      }
      break;
    case WM_CLOSE:
      if (close_to_tray_ && !quitting_) {
        ShowWindow(hwnd, SW_HIDE);
        return 0;
      }
      break;
  }

  // Give Flutter, including plugins, an opportunity to handle window messages.
  if (flutter_controller_) {
    std::optional<LRESULT> result =
        flutter_controller_->HandleTopLevelWindowProc(hwnd, message, wparam,
                                                      lparam);
    if (result) {
      return *result;
    }
  }

  switch (message) {
    case WM_FONTCHANGE:
      flutter_controller_->engine()->ReloadSystemFonts();
      break;
  }

  return Win32Window::MessageHandler(hwnd, message, wparam, lparam);
}
