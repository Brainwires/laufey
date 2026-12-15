// Copyright 2026 the Denext authors. MIT license.
//
// Native OS speech recognition on Windows (API 71): WinRT
// Windows::Media::SpeechRecognition::SpeechRecognizer running continuous
// dictation on a dedicated MTA worker thread.

#include "laufey_speech_recognition.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <roapi.h>
#include <windows.foundation.h>
#include <windows.globalization.h>
#include <windows.media.speechrecognition.h>
#include <winstring.h>
#include <wrl/client.h>
#include <wrl/event.h>
#include <wrl/wrappers/corewrappers.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

namespace laufey_common {

std::wstring Utf8ToWide(const std::string& s);  // strings_win.cc

namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;

namespace WF = ABI::Windows::Foundation;
namespace WG = ABI::Windows::Globalization;
namespace WSR = ABI::Windows::Media::SpeechRecognition;

std::string WideToUtf8(const wchar_t* ws) {
  if (!ws || !*ws)
    return {};
  int needed =
      WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
  if (needed <= 1)
    return {};
  std::string out(static_cast<size_t>(needed - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), needed, nullptr, nullptr);
  return out;
}

std::string JsonEscape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  out.push_back('"');
  for (unsigned char c : s) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  out.push_back('"');
  return out;
}

template <typename TResult>
HRESULT AwaitOperation(WF::IAsyncOperation<TResult>* op, TResult* out) {
  if (!op)
    return E_POINTER;
  HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!ev)
    return E_OUTOFMEMORY;
  auto handler = Callback<WF::IAsyncOperationCompletedHandler<TResult>>(
      [ev](WF::IAsyncOperation<TResult>*, WF::AsyncStatus) -> HRESULT {
        SetEvent(ev);
        return S_OK;
      });
  HRESULT hr = op->put_Completed(handler.Get());
  if (SUCCEEDED(hr)) {
    WaitForSingleObject(ev, 15000);
    hr = op->GetResults(out);
  }
  CloseHandle(ev);
  return hr;
}

HRESULT AwaitAction(WF::IAsyncAction* action) {
  if (!action)
    return E_POINTER;
  HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!ev)
    return E_OUTOFMEMORY;
  auto handler = Callback<WF::IAsyncActionCompletedHandler>(
      [ev](WF::IAsyncAction*, WF::AsyncStatus) -> HRESULT {
        SetEvent(ev);
        return S_OK;
      });
  HRESULT hr = action->put_Completed(handler.Get());
  if (SUCCEEDED(hr)) {
    WaitForSingleObject(ev, 15000);
    hr = action->GetResults();
  }
  CloseHandle(ev);
  return hr;
}

std::mutex g_stt_mutex;
uint64_t g_stt_gen = 0;
bool g_stt_active = false;
laufey_speech_recognition_event_fn g_stt_cb = nullptr;
void* g_stt_ud = nullptr;
HANDLE g_stt_stop_event = nullptr;

void EmitEvent(uint64_t gen, const std::string& json) {
  laufey_speech_recognition_event_fn cb = nullptr;
  void* ud = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_stt_mutex);
    if (!g_stt_active || g_stt_gen != gen || !g_stt_cb)
      return;
    cb = g_stt_cb;
    ud = g_stt_ud;
  }
  cb(ud, json.c_str());
}

void RunSession(uint64_t gen, std::string lang, bool interim_results,
                HANDLE stop_event) {
  HRESULT hr_init = RoInitialize(RO_INIT_MULTITHREADED);
  bool did_init = SUCCEEDED(hr_init);

  auto finish = [&](const std::string& error_json) {
    if (!error_json.empty()) {
      EmitEvent(gen, error_json);
    } else {
      EmitEvent(gen, "{\"type\":\"end\"}");
    }
    {
      std::lock_guard<std::mutex> lock(g_stt_mutex);
      if (g_stt_gen == gen) {
        g_stt_active = false;
        g_stt_cb = nullptr;
        g_stt_ud = nullptr;
        if (g_stt_stop_event == stop_event)
          g_stt_stop_event = nullptr;
      }
    }
    CloseHandle(stop_event);
    if (did_init)
      RoUninitialize();
  };

  ComPtr<WSR::ISpeechRecognizer> recognizer;
  HRESULT hr = E_FAIL;

  if (!lang.empty()) {
    ComPtr<WG::ILanguageFactory> lang_factory;
    hr = RoGetActivationFactory(
        HStringReference(RuntimeClass_Windows_Globalization_Language).Get(),
        IID_PPV_ARGS(&lang_factory));
    ComPtr<WG::ILanguage> win_lang;
    if (SUCCEEDED(hr) && lang_factory) {
      std::wstring wlang = Utf8ToWide(lang);
      hr = lang_factory->CreateLanguage(HStringReference(wlang.c_str()).Get(),
                                        &win_lang);
    }
    ComPtr<WSR::ISpeechRecognizerFactory> rec_factory;
    if (SUCCEEDED(hr) && win_lang) {
      hr = RoGetActivationFactory(
          HStringReference(
              RuntimeClass_Windows_Media_SpeechRecognition_SpeechRecognizer)
              .Get(),
          IID_PPV_ARGS(&rec_factory));
    }
    if (SUCCEEDED(hr) && rec_factory && win_lang) {
      hr = rec_factory->Create(win_lang.Get(), &recognizer);
    }
  }
  if (!recognizer) {
    ComPtr<IInspectable> insp;
    hr = RoActivateInstance(
        HStringReference(
            RuntimeClass_Windows_Media_SpeechRecognition_SpeechRecognizer)
            .Get(),
        &insp);
    if (SUCCEEDED(hr) && insp) {
      hr = insp.As(&recognizer);
    }
  }
  if (FAILED(hr) || !recognizer) {
    finish(
        "{\"type\":\"error\",\"code\":\"unavailable\","
        "\"message\":\"Windows SpeechRecognizer could not be initialized\"}");
    return;
  }

  ComPtr<WF::IAsyncOperation<WSR::SpeechRecognitionCompilationResult*>>
      compile_op;
  hr = recognizer->CompileConstraintsAsync(&compile_op);
  ComPtr<WSR::ISpeechRecognitionCompilationResult> compile_res;
  if (SUCCEEDED(hr)) {
    hr = AwaitOperation(compile_op.Get(), compile_res.GetAddressOf());
  }
  if (FAILED(hr) || !compile_res) {
    finish(
        "{\"type\":\"error\",\"code\":\"compile_failed\","
        "\"message\":\"Failed to compile speech recognition constraints\"}");
    return;
  }

  ComPtr<WSR::ISpeechRecognizer2> recognizer2;
  if (FAILED(recognizer.As(&recognizer2)) || !recognizer2) {
    finish(
        "{\"type\":\"error\",\"code\":\"unsupported\","
        "\"message\":\"Continuous speech recognition is not available\"}");
    return;
  }

  ComPtr<WSR::ISpeechContinuousRecognitionSession> session;
  if (FAILED(recognizer2->get_ContinuousRecognitionSession(&session)) ||
      !session) {
    finish(
        "{\"type\":\"error\",\"code\":\"unsupported\","
        "\"message\":\"Failed to obtain continuous recognition session\"}");
    return;
  }

  EventRegistrationToken hyp_tok{};
  if (interim_results) {
    auto hyp_cb = Callback<WF::ITypedEventHandler<
        WSR::SpeechRecognizer*,
        WSR::SpeechRecognitionHypothesisGeneratedEventArgs*>>(
        [gen](WSR::ISpeechRecognizer*,
              WSR::ISpeechRecognitionHypothesisGeneratedEventArgs* args)
            -> HRESULT {
          if (!args)
            return S_OK;
          ComPtr<WSR::ISpeechRecognitionHypothesis> hyp;
          if (SUCCEEDED(args->get_Hypothesis(&hyp)) && hyp) {
            HSTRING htext = nullptr;
            if (SUCCEEDED(hyp->get_Text(&htext)) && htext) {
              std::string text =
                  WideToUtf8(WindowsGetStringRawBuffer(htext, nullptr));
              WindowsDeleteString(htext);
              EmitEvent(gen, "{\"type\":\"result\",\"transcript\":" +
                                 JsonEscape(text) + ",\"isFinal\":false}");
            }
          }
          return S_OK;
        });
    recognizer2->add_HypothesisGenerated(hyp_cb.Get(), &hyp_tok);
  }

  EventRegistrationToken res_tok{};
  auto res_cb = Callback<WF::ITypedEventHandler<
      WSR::SpeechContinuousRecognitionSession*,
      WSR::SpeechContinuousRecognitionResultGeneratedEventArgs*>>(
      [gen](WSR::ISpeechContinuousRecognitionSession*,
            WSR::SpeechContinuousRecognitionResultGeneratedEventArgs* args)
          -> HRESULT {
        if (!args)
          return S_OK;
        ComPtr<WSR::ISpeechRecognitionResult> res;
        if (SUCCEEDED(args->get_Result(&res)) && res) {
          HSTRING htext = nullptr;
          if (SUCCEEDED(res->get_Text(&htext)) && htext) {
            std::string text =
                WideToUtf8(WindowsGetStringRawBuffer(htext, nullptr));
            WindowsDeleteString(htext);
            double conf = 0.0;
            res->get_RawConfidence(&conf);
            char conf_buf[32];
            std::snprintf(conf_buf, sizeof(conf_buf), "%.4f", conf);
            EmitEvent(
                gen, "{\"type\":\"result\",\"transcript\":" + JsonEscape(text) +
                         ",\"isFinal\":true,\"confidence\":" + conf_buf + "}");
          }
        }
        return S_OK;
      });
  session->add_ResultGenerated(res_cb.Get(), &res_tok);

  HANDLE completed_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  EventRegistrationToken comp_tok{};
  auto comp_cb = Callback<WF::ITypedEventHandler<
      WSR::SpeechContinuousRecognitionSession*,
      WSR::SpeechContinuousRecognitionCompletedEventArgs*>>(
      [completed_ev](
          WSR::ISpeechContinuousRecognitionSession*,
          WSR::ISpeechContinuousRecognitionCompletedEventArgs*) -> HRESULT {
        if (completed_ev)
          SetEvent(completed_ev);
        return S_OK;
      });
  session->add_Completed(comp_cb.Get(), &comp_tok);

  ComPtr<WF::IAsyncAction> start_action;
  hr = session->StartAsync(&start_action);
  if (SUCCEEDED(hr)) {
    hr = AwaitAction(start_action.Get());
  }
  if (FAILED(hr)) {
    session->remove_ResultGenerated(res_tok);
    session->remove_Completed(comp_tok);
    if (interim_results)
      recognizer2->remove_HypothesisGenerated(hyp_tok);
    if (completed_ev)
      CloseHandle(completed_ev);
    std::string code = (hr == static_cast<HRESULT>(0x80045509))
                           ? "permission_denied"
                           : "start_failed";
    finish("{\"type\":\"error\",\"code\":\"" + code +
           "\",\"message\":\"Failed to start Windows speech recognition\"}");
    return;
  }

  HANDLE waits[2] = {stop_event, completed_ev};
  WaitForMultipleObjects(completed_ev ? 2 : 1, waits, FALSE, INFINITE);

  ComPtr<WF::IAsyncAction> stop_action;
  if (SUCCEEDED(session->StopAsync(&stop_action)) && stop_action) {
    AwaitAction(stop_action.Get());
  }
  session->remove_ResultGenerated(res_tok);
  session->remove_Completed(comp_tok);
  if (interim_results)
    recognizer2->remove_HypothesisGenerated(hyp_tok);
  if (completed_ev)
    CloseHandle(completed_ev);

  finish("");
}

}  // namespace

bool SpeechRecognitionSupported() {
  return true;
}

int32_t SpeechRecognitionStart(const char* lang, bool /*on_device_only*/,
                               bool interim_results,
                               laufey_speech_recognition_event_fn callback,
                               void* user_data) {
  if (!callback)
    return LAUFEY_SPEECH_FAILED;

  HANDLE stop_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (!stop_ev)
    return LAUFEY_SPEECH_FAILED;

  uint64_t gen = 0;
  std::string lang_str = lang ? std::string(lang) : std::string();
  {
    std::lock_guard<std::mutex> lock(g_stt_mutex);
    if (g_stt_stop_event) {
      SetEvent(g_stt_stop_event);
    }
    g_stt_gen++;
    gen = g_stt_gen;
    g_stt_active = true;
    g_stt_cb = callback;
    g_stt_ud = user_data;
    g_stt_stop_event = stop_ev;
  }

  std::thread(RunSession, gen, std::move(lang_str), interim_results, stop_ev)
      .detach();
  return LAUFEY_SPEECH_DONE;
}

void SpeechRecognitionStop() {
  std::lock_guard<std::mutex> lock(g_stt_mutex);
  if (g_stt_stop_event) {
    SetEvent(g_stt_stop_event);
  }
}

char* SpeechRecognitionLocalesJson() {
  wchar_t locale_name[LOCALE_NAME_MAX_LENGTH] = {};
  std::string out = "[]";
  if (GetUserDefaultLocaleName(locale_name, LOCALE_NAME_MAX_LENGTH) > 0) {
    out = "[" + JsonEscape(WideToUtf8(locale_name)) + "]";
  }
  char* copy = static_cast<char*>(std::malloc(out.size() + 1));
  if (copy)
    std::memcpy(copy, out.c_str(), out.size() + 1);
  return copy;
}

}  // namespace laufey_common
