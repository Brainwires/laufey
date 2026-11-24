// Copyright 2025 Divy Srivastava. All rights reserved. MIT license.
//
// gtk_message_dialog-based dialogs. Both backends (CEF, webview) link
// GTK on Linux (GTK 3, or GTK 4 for the webview backend: laufey_gtk.h), so
// we can use the in-process dialog rather than shelling out to zenity.

#include "laufey_gtk.h"

#include "laufey_backend_common.h"
#include "laufey_menu.h"
#include "laufey_message_dialog.h"
#include "laufey_window.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace laufey_common {

namespace {

// The dialogs RunGtkDialog is running, innermost last. UI thread only.
std::vector<GtkDialog*>& RunningDialogs() {
  static auto* dialogs = new std::vector<GtkDialog*>;
  return *dialogs;
}

gboolean CancelRunningDialogs(gpointer) {
  // gtk_dialog_response only asks each nested loop to end (they return once
  // this source is done), so every dialog stays alive and listed meanwhile.
  for (GtkDialog* dialog : std::vector<GtkDialog*>(RunningDialogs()))
    gtk_dialog_response(dialog, GTK_RESPONSE_CANCEL);
  return G_SOURCE_REMOVE;
}

#if LAUFEY_GTK4
// gtk_dialog_run for GTK 4, which has none: the dialog is shown modal and a
// nested main loop runs until it answers or goes away.
struct DialogRun {
  GMainLoop* loop;
  gint response;
};

void OnRunResponse(GtkDialog*, gint response, gpointer data) {
  auto* run = static_cast<DialogRun*>(data);
  run->response = response;
  if (g_main_loop_is_running(run->loop))
    g_main_loop_quit(run->loop);
}

void OnRunDestroy(GtkWidget*, gpointer data) {
  auto* run = static_cast<DialogRun*>(data);
  if (g_main_loop_is_running(run->loop))
    g_main_loop_quit(run->loop);
}

gint RunDialogLoop(GtkDialog* dialog) {
  DialogRun run = {g_main_loop_new(nullptr, FALSE), GTK_RESPONSE_NONE};
  g_object_ref(dialog);
  gulong response_id =
      g_signal_connect(dialog, "response", G_CALLBACK(OnRunResponse), &run);
  gulong destroy_id =
      g_signal_connect(dialog, "destroy", G_CALLBACK(OnRunDestroy), &run);
  gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
  gtk_window_present(GTK_WINDOW(dialog));
  g_main_loop_run(run.loop);
  g_signal_handler_disconnect(dialog, response_id);
  g_signal_handler_disconnect(dialog, destroy_id);
  g_object_unref(dialog);
  g_main_loop_unref(run.loop);
  return run.response;
}
#endif

}  // namespace

int RunGtkDialog(void* dialog) {
  GtkDialog* dlg = GTK_DIALOG(dialog);
  // Quitting already: CancelGtkDialogsForQuit has run (or is queued behind
  // this) and wouldn't see a dialog that starts now.
  if (IsQuitting())
    return GTK_RESPONSE_CANCEL;
  std::vector<GtkDialog*>& running = RunningDialogs();
  running.push_back(dlg);
#if LAUFEY_GTK4
  gint result = RunDialogLoop(dlg);
#else
  gint result = gtk_dialog_run(dlg);
#endif
  running.erase(std::find(running.begin(), running.end(), dlg));
  return result;
}

void CancelGtkDialogsForQuit() {
  // An idle source, not g_main_context_invoke: that runs the function right
  // here when no thread owns the context (before the loop starts), which
  // could be a thread other than the UI thread.
  g_idle_add_full(G_PRIORITY_HIGH, CancelRunningDialogs, nullptr, nullptr);
  // The message dialogs (API 54) run no nested loop, but end with the app.
  CancelGtkMessageDialogsForQuit();
}

int ShowDialogLinux(int dialog_type, const std::string& title,
                    const std::string& message,
                    const std::string& default_value, char** out_input_value) {
  if (out_input_value)
    *out_input_value = nullptr;

  // gtk_dialog_run is a nested main loop on this (the UI) thread.
  ScopedNativeModalLoop modal_loop;
  GtkWindow* parent = nullptr;

  if (dialog_type == LAUFEY_DIALOG_ALERT) {
    GtkWidget* dlg = gtk_message_dialog_new(
        parent, GTK_DIALOG_MODAL, GTK_MESSAGE_INFO, GTK_BUTTONS_OK, "%s",
        message.c_str());
    if (!title.empty())
      gtk_window_set_title(GTK_WINDOW(dlg), title.c_str());
    RunGtkDialog(dlg);
    laufey_gtk::DestroyWindow(dlg);
    return 1;
  }
  if (dialog_type == LAUFEY_DIALOG_CONFIRM) {
    GtkWidget* dlg = gtk_message_dialog_new(
        parent, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_OK_CANCEL,
        "%s", message.c_str());
    if (!title.empty())
      gtk_window_set_title(GTK_WINDOW(dlg), title.c_str());
    gint result = RunGtkDialog(dlg);
    laufey_gtk::DestroyWindow(dlg);
    return (result == GTK_RESPONSE_OK) ? 1 : 0;
  }
  if (dialog_type == LAUFEY_DIALOG_PROMPT) {
    GtkWidget* dlg = gtk_message_dialog_new(
        parent, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_OK_CANCEL,
        "%s", message.c_str());
    if (!title.empty())
      gtk_window_set_title(GTK_WINDOW(dlg), title.c_str());
    GtkWidget* content = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    GtkWidget* entry = gtk_entry_new();
    laufey_gtk::SetEntryText(entry, default_value.c_str());
    laufey_gtk::BoxAdd(content, entry);
    gtk_widget_set_visible(entry, TRUE);

    gint result = RunGtkDialog(dlg);
    int rc = 0;
    if (result == GTK_RESPONSE_OK) {
      const char* text = laufey_gtk::EntryText(entry);
      if (out_input_value && text)
        *out_input_value = strdup(text);
      rc = 1;
    }
    laufey_gtk::DestroyWindow(dlg);
    return rc;
  }
  return 0;
}

}  // namespace laufey_common
