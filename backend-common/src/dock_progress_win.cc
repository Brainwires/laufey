// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// The dock progress bar on Windows (laufey_dock_progress.h): ITaskbarList3's
// SetProgressValue / SetProgressState on the taskbar button of every
// top-level window the backends track. The shell drops a button's progress
// when it recreates the button (Explorer restarting) and ignores calls made
// before the button exists, so a tracked window applies the current state
// again on "TaskbarButtonCreated"; that also covers a window created while a
// bar shows, or with no window open when it was set.
//
// ITaskbarList3 is an apartment-threaded COM object: each window applies the
// state on its own thread (a posted message, through a comctl32 subclass),
// with that thread's own instance.
//
// The same windows carry the dock badge's overlay icon (dock_badge_win.cc,
// laufey_dock_badge.h): applied on its own posted message, with the
// progress on "TaskbarButtonCreated", and again on WM_DPICHANGED, as the
// icon is drawn for the window's DPI.

#include "laufey_dock_badge.h"
#include "laufey_dock_progress.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commctrl.h>
#include <shobjidl.h>

#include <cmath>
#include <mutex>
#include <set>

namespace laufey_common {

namespace {

constexpr UINT_PTR kProgressSubclassId = 0x4C445047;  // 'LDPG'

std::mutex g_mutex;
std::set<HWND> g_windows;

UINT TaskbarButtonCreatedMessage() {
  static const UINT msg = RegisterWindowMessageW(L"TaskbarButtonCreated");
  return msg;
}

UINT ApplyProgressMessage() {
  static const UINT msg = RegisterWindowMessageW(L"LaufeyDockProgress");
  return msg;
}

UINT ApplyOverlayMessage() {
  static const UINT msg = RegisterWindowMessageW(L"LaufeyDockBadgeOverlay");
  return msg;
}

// This thread's taskbar list, or null (COM not initialised on it yet: tried
// again on the next apply).
ITaskbarList3* Taskbar() {
  thread_local ITaskbarList3* list = nullptr;
  if (list)
    return list;
  ITaskbarList3* l = nullptr;
  if (FAILED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&l))) ||
      !l)
    return nullptr;
  if (FAILED(l->HrInit())) {
    l->Release();
    return nullptr;
  }
  list = l;
  return list;
}

void Apply(HWND hwnd) {
  ITaskbarList3* list = Taskbar();
  if (!list)
    return;
  DockProgress p = CurrentDockProgress();
  TBPFLAG flag = TBPF_NOPROGRESS;
  switch (p.state) {
    case LAUFEY_DOCK_PROGRESS_NORMAL:
      flag = TBPF_NORMAL;
      break;
    case LAUFEY_DOCK_PROGRESS_INDETERMINATE:
      flag = TBPF_INDETERMINATE;
      break;
    case LAUFEY_DOCK_PROGRESS_ERROR:
      flag = TBPF_ERROR;
      break;
    case LAUFEY_DOCK_PROGRESS_PAUSED:
      flag = TBPF_PAUSED;
      break;
    default:
      break;
  }
  // The value first: SetProgressValue turns NOPROGRESS / INDETERMINATE into
  // NORMAL, and the state set after it keeps ERROR / PAUSED.
  if (flag == TBPF_NORMAL || flag == TBPF_ERROR || flag == TBPF_PAUSED) {
    list->SetProgressValue(
        hwnd, static_cast<ULONGLONG>(std::lround(p.value * 1000)), 1000);
  }
  list->SetProgressState(hwnd, flag);
}

LRESULT CALLBACK ProgressSubclass(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                  UINT_PTR, DWORD_PTR) {
  if (msg == ApplyProgressMessage() ||
      (msg == TaskbarButtonCreatedMessage() && msg != 0)) {
    Apply(hwnd);
    if (msg == ApplyProgressMessage())
      return 0;
    // A new button: the overlay too.
    ApplyTaskbarOverlayWin(hwnd, Taskbar());
  } else if (msg == ApplyOverlayMessage() && msg != 0) {
    ApplyTaskbarOverlayWin(hwnd, Taskbar());
    return 0;
  } else if (msg == WM_DPICHANGED) {
    // Drawn again at the new DPI once this message is handled.
    if (!CurrentOverlayBadgeWin().empty())
      PostMessageW(hwnd, ApplyOverlayMessage(), 0, 0);
  } else if (msg == WM_NCDESTROY) {
    RemoveWindowSubclass(hwnd, ProgressSubclass, kProgressSubclassId);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_windows.erase(hwnd);
  }
  return DefSubclassProc(hwnd, msg, wp, lp);
}

}  // namespace

void TrackTaskbarProgressWin(void* hwnd_ptr) {
  HWND hwnd = static_cast<HWND>(hwnd_ptr);
  if (!hwnd || !IsWindow(hwnd))
    return;
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_windows.insert(hwnd).second)
      return;
  }
  // A window running elevated hears the shell's message only when allowed.
  ChangeWindowMessageFilterEx(hwnd, TaskbarButtonCreatedMessage(), MSGFLT_ALLOW,
                              nullptr);
  if (!SetWindowSubclass(hwnd, ProgressSubclass, kProgressSubclassId, 0)) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_windows.erase(hwnd);
    return;
  }
  if (CurrentDockProgress().state != LAUFEY_DOCK_PROGRESS_NONE)
    PostMessageW(hwnd, ApplyProgressMessage(), 0, 0);
  if (!CurrentOverlayBadgeWin().empty())
    PostMessageW(hwnd, ApplyOverlayMessage(), 0, 0);
}

void ApplyTaskbarProgressWin() {
  std::lock_guard<std::mutex> lock(g_mutex);
  for (HWND hwnd : g_windows)
    PostMessageW(hwnd, ApplyProgressMessage(), 0, 0);
}

void PostTaskbarOverlayToTrackedWindowsWin() {
  std::lock_guard<std::mutex> lock(g_mutex);
  for (HWND hwnd : g_windows)
    PostMessageW(hwnd, ApplyOverlayMessage(), 0, 0);
}

}  // namespace laufey_common
