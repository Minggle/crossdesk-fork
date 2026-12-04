#include "clipboard.h"

#include <windows.h>
#include <objidl.h>
#include <algorithm>
namespace Gdiplus {
using std::max;
using std::min;
}  // namespace Gdiplus
#include <gdiplus.h>
#include <shellapi.h>
#include <shlobj.h>

<<<<<<< HEAD
#include <algorithm>
#include <climits>
#include <cstring>
=======
#include <cstddef>
#include <cstring>
#include <memory>
>>>>>>> d5f2583b (feat(clipboard): add cross-platform desktop clipboard image sync)
#include <string>

#include "clipboard_image_protocol.h"
#include "platform/clipboard_backend.h"
#include "rd_log.h"
#include "filesystem_utf8.h"

namespace crossdesk {
namespace {

HWND g_clipboard_window = nullptr;
constexpr const char* kClipboardWindowClass = "CrossDeskClipboardMonitor";

struct CloseClipboardOnExit {
  bool open = true;
  void Close() {
    if (open) CloseClipboard();
    open = false;
  }
  ~CloseClipboardOnExit() { Close(); }
};

HWND ClipboardOwnerWindow() {
  // OpenClipboard(NULL) cannot own a clipboard after EmptyClipboard().
  static HWND owner = CreateWindowExW(0, L"STATIC", L"CrossDesk clipboard",
      0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
  return owner;
}

constexpr CLSID kPngEncoderClsid = {
    0x557cf406, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};

bool EnsureGdiplusInitialized() {
  static const bool initialized = []() {
    Gdiplus::GdiplusStartupInput input;
    ULONG_PTR token = 0;
    return Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok;
  }();
  return initialized;
}

std::string EncodeBitmapToPng(Gdiplus::Bitmap* bitmap) {
  if (!bitmap || bitmap->GetLastStatus() != Gdiplus::Ok ||
      bitmap->GetWidth() == 0 || bitmap->GetHeight() == 0) {
    return {};
  }
  IStream* stream = nullptr;
  if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || !stream) {
    return {};
  }
  std::string result;
  if (bitmap->Save(stream, &kPngEncoderClsid, nullptr) == Gdiplus::Ok) {
    HGLOBAL hglobal = nullptr;
    if (SUCCEEDED(GetHGlobalFromStream(stream, &hglobal)) && hglobal) {
      const SIZE_T size = GlobalSize(hglobal);
      if (size > 0 && size <= clipboard_image::kMaxImageBytes) {
        if (const void* locked = GlobalLock(hglobal)) {
          const std::string_view view(static_cast<const char*>(locked), size);
          if (clipboard_image::ValidPng(view)) {
            result.assign(view.data(), view.size());
          }
          GlobalUnlock(hglobal);
        }
      }
    }
  }
  stream->Release();
  return result;
}

std::unique_ptr<Gdiplus::Bitmap> BitmapFromClipboardDib(HANDLE handle) {
  if (!handle) return nullptr;
  const SIZE_T size = GlobalSize(handle);
  if (size < sizeof(BITMAPINFOHEADER)) return nullptr;
  const void* locked = GlobalLock(handle);
  if (!locked) return nullptr;

  std::unique_ptr<Gdiplus::Bitmap> bitmap;
  const auto* base = static_cast<const unsigned char*>(locked);
  const auto* header = reinterpret_cast<const BITMAPINFOHEADER*>(base);
  if (header->biSize >= sizeof(BITMAPINFOHEADER) && header->biSize <= size &&
      header->biWidth > 0 && header->biHeight != 0) {
    SIZE_T offset = header->biSize;
    if (header->biCompression == BI_BITFIELDS &&
        header->biSize == sizeof(BITMAPINFOHEADER)) {
      offset += 3 * sizeof(DWORD);
    } else if (header->biBitCount <= 8) {
      const DWORD colors =
          header->biClrUsed ? header->biClrUsed : (1u << header->biBitCount);
      offset += static_cast<SIZE_T>(colors) * sizeof(RGBQUAD);
    }
    if (offset < size) {
      auto* raw = Gdiplus::Bitmap::FromBITMAPINFO(
          reinterpret_cast<const BITMAPINFO*>(base),
          const_cast<unsigned char*>(base + offset));
      if (raw) {
        if (raw->GetLastStatus() == Gdiplus::Ok) {
          bitmap.reset(raw);
        } else {
          delete raw;
        }
      }
    }
  }
  GlobalUnlock(handle);
  return bitmap;
}
LRESULT CALLBACK ClipboardWindowProc(HWND window, UINT message, WPARAM wparam,
                                     LPARAM lparam) {
  if (message == WM_CLIPBOARDUPDATE) {
    platform::HandleClipboardChange();
    return 0;
  }
  return DefWindowProc(window, message, wparam, lparam);
}

}  // namespace

std::optional<std::string> Clipboard::TryGetText() {
  if (!OpenClipboard(nullptr)) return std::nullopt;
  CloseClipboardOnExit close;
  if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return std::string{};

  HANDLE data = GetClipboardData(CF_UNICODETEXT);
  if (!data) return std::nullopt;
  const auto* text = static_cast<const wchar_t*>(GlobalLock(data));
  if (!text) return std::nullopt;
  struct Unlock {
    HANDLE data;
    ~Unlock() { GlobalUnlock(data); }
  } unlock{data};
  const auto capacity = GlobalSize(data) / sizeof(wchar_t);
  const auto length = std::find(text, text + capacity, L'\0') - text;
  if (static_cast<size_t>(length) == capacity || length > INT_MAX) return std::nullopt;
  if (length == 0) return std::string{};
  const int count = static_cast<int>(length);
  const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, count, nullptr, 0, nullptr, nullptr);
  if (!bytes) return std::nullopt;
  std::string result(bytes, '\0');
  if (!WideCharToMultiByte(CP_UTF8, 0, text, count, result.data(), bytes, nullptr, nullptr))
    return std::nullopt;
  return result;
}

std::string Clipboard::GetText() {
  return TryGetText().value_or(std::string{});
}

bool Clipboard::SetText(const std::string& text) {
  return TrySetText(text, std::nullopt) == TextWriteResult::Written;
}

Clipboard::TextWriteResult Clipboard::TrySetText(
    const std::string& text, std::optional<uint64_t> expected_change, uint64_t* written_sequence) {
  const HWND owner = ClipboardOwnerWindow();
  if (!owner) return TextWriteResult::Failed;
  if (!OpenClipboard(owner)) return TextWriteResult::Busy;
  CloseClipboardOnExit close;
  if (expected_change && *expected_change != ChangeCount())
    return TextWriteResult::Superseded;

  const int size =
      MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
  HGLOBAL memory =
      size > 0 ? GlobalAlloc(GMEM_MOVEABLE, size * sizeof(wchar_t)) : nullptr;
  if (!memory) return TextWriteResult::Failed;

  wchar_t* output = static_cast<wchar_t*>(GlobalLock(memory));
  const bool converted = output &&
      MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, output, size) == size;
  if (output) GlobalUnlock(memory);
  if (!converted || !EmptyClipboard() || !SetClipboardData(CF_UNICODETEXT, memory)) {
    GlobalFree(memory);
    return TextWriteResult::Failed;
  }
  if (written_sequence) {
    const auto before_close = ChangeCount();
    close.Close();
    // Windows synthesizes more text formats on close, advancing the sequence.
    // If another writer already took ownership, leave its copy unsampled.
    const auto after_close = ChangeCount();
    *written_sequence = GetClipboardOwner() == owner ? after_close : before_close;
  }
  return TextWriteResult::Written;
}

bool Clipboard::HasText() {
  if (!OpenClipboard(nullptr)) return false;
  const bool result = IsClipboardFormatAvailable(CF_UNICODETEXT) ||
                      IsClipboardFormatAvailable(CF_TEXT);
  CloseClipboard();
  return result;
}

std::optional<std::vector<std::string>> Clipboard::GetFiles(uint64_t* sequence) {
  if (!IsClipboardFormatAvailable(CF_HDROP)) return std::vector<std::string>{};
  // Preserve file precedence when another process briefly holds the clipboard.
  if (!OpenClipboard(nullptr)) return std::nullopt;
  CloseClipboardOnExit close;
  if (sequence && ChangeCount() != *sequence) return std::nullopt;
  const auto drop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
  std::vector<std::string> paths;
  const UINT count = drop ? DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0) : 0;
  if (count <= 128) for (UINT i = 0; i < count; ++i) {
    const UINT size = DragQueryFileW(drop, i, nullptr, 0);
    std::wstring path(size + 1, L'\0');
    if (!size || !DragQueryFileW(drop, i, path.data(), size + 1)) break;
    path.resize(size);
    const auto utf8 = std::filesystem::path(path).u8string();
    paths.emplace_back(utf8.begin(), utf8.end());
  }
  if (!count || paths.size() != count) return std::nullopt;
  if (sequence) *sequence = ChangeCount();
  return paths;
}

uint64_t Clipboard::ChangeCount() { return GetClipboardSequenceNumber(); }

bool Clipboard::SetFiles(const std::vector<std::string>& paths) {
  if (paths.empty()) return false;
  std::wstring list;
  for (const auto& path : paths) {
    const auto native = PathFromUtf8(path);
    if (!native.is_absolute()) return false;
    list.append(native.native()); list.push_back(L'\0');
  }
  list.push_back(L'\0');
  HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT,
                               sizeof(DROPFILES) + list.size() * sizeof(wchar_t));
  if (!memory) return false;
  auto* drop = static_cast<DROPFILES*>(GlobalLock(memory));
  if (!drop) { GlobalFree(memory); return false; }
  drop->pFiles = sizeof(DROPFILES); drop->fWide = TRUE;
  memcpy(reinterpret_cast<char*>(drop) + sizeof(DROPFILES), list.data(),
         list.size() * sizeof(wchar_t));
  GlobalUnlock(memory);
  // OpenClipboard(NULL) cannot own a clipboard after EmptyClipboard().
  const HWND owner = ClipboardOwnerWindow();
  if (!owner || !OpenClipboard(owner)) { GlobalFree(memory); return false; }
  const bool ok = EmptyClipboard() && SetClipboardData(CF_HDROP, memory);
  if (!ok) GlobalFree(memory);
  if (ok) {
    // Explorer must copy these temporary files, even if the source used Cut.
    HGLOBAL effect = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
    if (effect) {
      auto* value = static_cast<DWORD*>(GlobalLock(effect));
      if (value) {
        *value = DROPEFFECT_COPY; GlobalUnlock(effect);
        if (!SetClipboardData(RegisterClipboardFormatW(L"Preferred DropEffect"), effect))
          GlobalFree(effect);
      } else GlobalFree(effect);
    }
  }
  CloseClipboard();
  return ok;
}

std::optional<std::string> Clipboard::GetImagePng() {
  const UINT png_format = RegisterClipboardFormatW(L"PNG");
  const bool has_png = png_format != 0 && IsClipboardFormatAvailable(png_format);
  const bool has_dibv5 = IsClipboardFormatAvailable(CF_DIBV5) != FALSE;
  const bool has_dib = IsClipboardFormatAvailable(CF_DIB) != FALSE;
  const bool has_bitmap = IsClipboardFormatAvailable(CF_BITMAP) != FALSE;
  if (!has_png && !has_dibv5 && !has_dib && !has_bitmap) {
    return std::string{};
  }
  if (!OpenClipboard(nullptr)) return std::nullopt;

  std::string result;
  if (has_png) {
    if (HANDLE handle = GetClipboardData(png_format)) {
      const SIZE_T size = GlobalSize(handle);
      if (size > 0 && size <= clipboard_image::kMaxImageBytes) {
        if (const void* locked = GlobalLock(handle)) {
          const std::string_view view(static_cast<const char*>(locked), size);
          if (clipboard_image::ValidPng(view)) {
            result.assign(view.data(), view.size());
          }
          GlobalUnlock(handle);
        }
      }
    }
  }

  if (result.empty() && EnsureGdiplusInitialized()) {
    std::unique_ptr<Gdiplus::Bitmap> bitmap;
    if (has_dibv5) bitmap = BitmapFromClipboardDib(GetClipboardData(CF_DIBV5));
    if (!bitmap && has_dib) bitmap = BitmapFromClipboardDib(GetClipboardData(CF_DIB));
    if (!bitmap && has_bitmap) {
      if (HBITMAP hbmp = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP))) {
        auto* raw = Gdiplus::Bitmap::FromHBITMAP(hbmp, nullptr);
        if (raw) {
          if (raw->GetLastStatus() == Gdiplus::Ok) bitmap.reset(raw);
          else delete raw;
        }
      }
    }
    if (bitmap) result = EncodeBitmapToPng(bitmap.get());
  }

  CloseClipboard();
  return result;
}

bool Clipboard::SetImagePng(const std::string& png_data) {
  if (!clipboard_image::ValidPng(png_data) || !EnsureGdiplusInitialized()) {
    return false;
  }

  HGLOBAL stream_mem = GlobalAlloc(GMEM_MOVEABLE, png_data.size());
  if (!stream_mem) return false;
  if (void* dst = GlobalLock(stream_mem)) {
    std::memcpy(dst, png_data.data(), png_data.size());
    GlobalUnlock(stream_mem);
  } else {
    GlobalFree(stream_mem);
    return false;
  }

  IStream* stream = nullptr;
  if (FAILED(CreateStreamOnHGlobal(stream_mem, TRUE, &stream)) || !stream) {
    GlobalFree(stream_mem);
    return false;
  }
  std::unique_ptr<Gdiplus::Bitmap> bitmap(Gdiplus::Bitmap::FromStream(stream));
  stream->Release();
  if (!bitmap || bitmap->GetLastStatus() != Gdiplus::Ok) return false;

  const UINT width = bitmap->GetWidth();
  const UINT height = bitmap->GetHeight();
  if (width == 0 || height == 0 || width > 16384 || height > 16384) return false;

  HGLOBAL dib_mem = nullptr;
  Gdiplus::Rect rect(0, 0, static_cast<INT>(width), static_cast<INT>(height));
  Gdiplus::BitmapData locked{};
  if (bitmap->LockBits(&rect, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB,
                       &locked) == Gdiplus::Ok) {
    const SIZE_T row_bytes = static_cast<SIZE_T>(width) * 4;
    const SIZE_T image_bytes = row_bytes * height;
    dib_mem = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + image_bytes);
    if (dib_mem) {
      if (auto* out = static_cast<unsigned char*>(GlobalLock(dib_mem))) {
        BITMAPINFOHEADER header{};
        header.biSize = sizeof(BITMAPINFOHEADER);
        header.biWidth = static_cast<LONG>(width);
        header.biHeight = static_cast<LONG>(height);  // bottom-up DIB
        header.biPlanes = 1;
        header.biBitCount = 32;
        header.biCompression = BI_RGB;
        header.biSizeImage = static_cast<DWORD>(image_bytes);
        std::memcpy(out, &header, sizeof(header));
        unsigned char* dst_pixels = out + sizeof(header);
        const auto* src_base = static_cast<const unsigned char*>(locked.Scan0);
        for (UINT y = 0; y < height; ++y) {
          const unsigned char* src_row = src_base + static_cast<std::ptrdiff_t>(y) * locked.Stride;
          unsigned char* dst_row = dst_pixels + static_cast<SIZE_T>(height - 1 - y) * row_bytes;
          std::memcpy(dst_row, src_row, row_bytes);
        }
        GlobalUnlock(dib_mem);
      } else {
        GlobalFree(dib_mem);
        dib_mem = nullptr;
      }
    }
    bitmap->UnlockBits(&locked);
  }

  HGLOBAL png_mem = GlobalAlloc(GMEM_MOVEABLE, png_data.size());
  if (png_mem) {
    if (void* dst = GlobalLock(png_mem)) {
      std::memcpy(dst, png_data.data(), png_data.size());
      GlobalUnlock(png_mem);
    } else {
      GlobalFree(png_mem);
      png_mem = nullptr;
    }
  }
  if (!dib_mem && !png_mem) return false;

  HWND owner = ClipboardOwnerWindow();
  if (!owner || !OpenClipboard(owner)) {
    if (dib_mem) GlobalFree(dib_mem);
    if (png_mem) GlobalFree(png_mem);
    return false;
  }

  bool ok = EmptyClipboard() != FALSE;
  if (ok) {
    bool wrote_any = false;
    if (dib_mem) {
      if (SetClipboardData(CF_DIB, dib_mem)) {
        dib_mem = nullptr;
        wrote_any = true;
      }
    }
    const UINT png_format = RegisterClipboardFormatW(L"PNG");
    if (png_mem && png_format != 0) {
      if (SetClipboardData(png_format, png_mem)) {
        png_mem = nullptr;
        wrote_any = true;
      }
    }
    ok = wrote_any;
  }
  CloseClipboard();
  if (dib_mem) GlobalFree(dib_mem);
  if (png_mem) GlobalFree(png_mem);
  return ok;
}

namespace platform {

void RunClipboardMonitor(int) {
  WNDCLASSA window_class = {};
  window_class.lpfnWndProc = ClipboardWindowProc;
  window_class.hInstance = GetModuleHandle(nullptr);
  window_class.lpszClassName = kClipboardWindowClass;
  RegisterClassA(&window_class);

  g_clipboard_window = CreateWindowA(
      kClipboardWindowClass, nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
      nullptr, nullptr);
  if (!g_clipboard_window ||
      !AddClipboardFormatListener(g_clipboard_window)) {
    LOG_ERROR("Failed to initialize clipboard monitor window");
    if (g_clipboard_window) DestroyWindow(g_clipboard_window);
    g_clipboard_window = nullptr;
    return;
  }

  LOG_INFO("Clipboard event monitoring started (Windows)");
  MSG message = {};
  while (ClipboardMonitoring()) {
    const BOOL result = GetMessage(&message, nullptr, 0, 0);
    if (result == 0 || result == -1) break;
    TranslateMessage(&message);
    DispatchMessage(&message);
  }

  RemoveClipboardFormatListener(g_clipboard_window);
  DestroyWindow(g_clipboard_window);
  g_clipboard_window = nullptr;
  UnregisterClassA(kClipboardWindowClass, GetModuleHandle(nullptr));
}

void WakeClipboardMonitor() {
  if (g_clipboard_window) PostMessage(g_clipboard_window, WM_QUIT, 0, 0);
}

}  // namespace platform
}  // namespace crossdesk
