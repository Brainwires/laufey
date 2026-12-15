// Copyright 2026 the Denext authors. MIT license.
//
// Native OS speech recognition on macOS (API 71): SFSpeechRecognizer +
// AVAudioEngine streaming JSON events back to the embedder.

#include "laufey_speech_recognition.h"

#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>
#import <Speech/Speech.h>

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

namespace laufey_common {
namespace {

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
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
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

struct RecognitionSession {
  AVAudioEngine* engine = nil;
  SFSpeechRecognizer* recognizer = nil;
  SFSpeechAudioBufferRecognitionRequest* request = nil;
  SFSpeechRecognitionTask* task = nil;
  laufey_speech_recognition_event_fn callback = nullptr;
  void* user_data = nullptr;
  uint64_t generation = 0;
  bool active = false;
};

std::mutex g_stt_mutex;
RecognitionSession g_stt;

void EmitEvent(uint64_t gen, const std::string& json) {
  laufey_speech_recognition_event_fn cb = nullptr;
  void* ud = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_stt_mutex);
    if (!g_stt.active || g_stt.generation != gen || !g_stt.callback)
      return;
    cb = g_stt.callback;
    ud = g_stt.user_data;
  }
  cb(ud, json.c_str());
}

void TearDownSessionLocked() {
  g_stt.active = false;
  if (g_stt.engine) {
    if ([g_stt.engine isRunning]) {
      [g_stt.engine stop];
    }
    [[g_stt.engine inputNode] removeTapOnBus:0];
    g_stt.engine = nil;
  }
  if (g_stt.request) {
    [g_stt.request endAudio];
    g_stt.request = nil;
  }
  if (g_stt.task) {
    [g_stt.task cancel];
    g_stt.task = nil;
  }
  g_stt.recognizer = nil;
  g_stt.callback = nullptr;
  g_stt.user_data = nullptr;
}

void BeginCaptureOnAuthorized(uint64_t gen, std::string lang,
                              bool on_device_only, bool interim_results) {
  @autoreleasepool {
    NSLocale* locale = nil;
    if (!lang.empty()) {
      NSString* ident = [NSString stringWithUTF8String:lang.c_str()];
      locale = [NSLocale localeWithLocaleIdentifier:ident];
    }
    SFSpeechRecognizer* recognizer =
        locale ? [[SFSpeechRecognizer alloc] initWithLocale:locale]
               : [[SFSpeechRecognizer alloc] init];
    if (!recognizer || ![recognizer isAvailable]) {
      EmitEvent(gen, "{\"type\":\"error\",\"code\":\"unavailable\","
                     "\"message\":\"Speech recognizer is not available for the "
                     "requested locale\"}");
      std::lock_guard<std::mutex> lock(g_stt_mutex);
      if (g_stt.generation == gen)
        TearDownSessionLocked();
      return;
    }

    SFSpeechAudioBufferRecognitionRequest* request =
        [[SFSpeechAudioBufferRecognitionRequest alloc] init];
    request.shouldReportPartialResults = interim_results ? YES : NO;
    if (on_device_only) {
      if (!recognizer.supportsOnDeviceRecognition) {
        EmitEvent(gen, "{\"type\":\"error\",\"code\":\"on_device_unavailable\","
                       "\"message\":\"On-device speech recognition is not "
                       "supported for this locale\"}");
        std::lock_guard<std::mutex> lock(g_stt_mutex);
        if (g_stt.generation == gen)
          TearDownSessionLocked();
        return;
      }
      request.requiresOnDeviceRecognition = YES;
    }

    AVAudioEngine* engine = [[AVAudioEngine alloc] init];
    AVAudioInputNode* inputNode = [engine inputNode];
    AVAudioFormat* format = [inputNode outputFormatForBus:0];
    if (!format || format.channelCount == 0 || format.sampleRate <= 0) {
      EmitEvent(gen,
                "{\"type\":\"error\",\"code\":\"audio_input\","
                "\"message\":\"No active microphone input format available\"}");
      std::lock_guard<std::mutex> lock(g_stt_mutex);
      if (g_stt.generation == gen)
        TearDownSessionLocked();
      return;
    }

    [inputNode
        installTapOnBus:0
             bufferSize:1024
                 format:format
                  block:^(AVAudioPCMBuffer* buffer, AVAudioTime* /*when*/) {
                    [request appendAudioPCMBuffer:buffer];
                  }];

    NSError* startErr = nil;
    [engine prepare];
    if (![engine startAndReturnError:&startErr]) {
      [inputNode removeTapOnBus:0];
      std::string msg =
          startErr && startErr.localizedDescription
              ? std::string(startErr.localizedDescription.UTF8String)
              : "Failed to start audio engine";
      EmitEvent(gen, "{\"type\":\"error\",\"code\":\"audio_engine\","
                     "\"message\":" +
                         JsonEscape(msg) + "}");
      std::lock_guard<std::mutex> lock(g_stt_mutex);
      if (g_stt.generation == gen)
        TearDownSessionLocked();
      return;
    }

    SFSpeechRecognitionTask* task = [recognizer
        recognitionTaskWithRequest:request
                     resultHandler:^(SFSpeechRecognitionResult* result,
                                     NSError* error) {
                       if (result) {
                         NSString* text =
                             result.bestTranscription.formattedString ?: @"";
                         double confidence = 0.0;
                         NSArray<SFTranscriptionSegment*>* segs =
                             result.bestTranscription.segments;
                         if (segs.count > 0) {
                           double sum = 0.0;
                           for (SFTranscriptionSegment* s in segs) {
                             sum += s.confidence;
                           }
                           confidence = sum / static_cast<double>(segs.count);
                         }
                         char conf_buf[32];
                         std::snprintf(conf_buf, sizeof(conf_buf), "%.4f",
                                       confidence);
                         std::string ev =
                             "{\"type\":\"result\",\"transcript\":" +
                             JsonEscape(std::string(text.UTF8String)) +
                             ",\"isFinal\":" +
                             (result.isFinal ? "true" : "false") +
                             ",\"confidence\":" + conf_buf + "}";
                         EmitEvent(gen, ev);
                       }
                       if (error) {
                         std::string msg =
                             error.localizedDescription
                                 ? std::string(
                                       error.localizedDescription.UTF8String)
                                 : "Speech recognition error";
                         EmitEvent(gen,
                                   "{\"type\":\"error\",\"code\":\"recognition"
                                   "_failed\",\"message\":" +
                                       JsonEscape(msg) + "}");
                         std::lock_guard<std::mutex> lock(g_stt_mutex);
                         if (g_stt.generation == gen)
                           TearDownSessionLocked();
                         return;
                       }
                       if (result && result.isFinal) {
                         EmitEvent(gen, "{\"type\":\"end\"}");
                         std::lock_guard<std::mutex> lock(g_stt_mutex);
                         if (g_stt.generation == gen)
                           TearDownSessionLocked();
                       }
                     }];

    {
      std::lock_guard<std::mutex> lock(g_stt_mutex);
      if (!g_stt.active || g_stt.generation != gen) {
        [engine stop];
        [inputNode removeTapOnBus:0];
        [request endAudio];
        [task cancel];
        return;
      }
      g_stt.engine = engine;
      g_stt.recognizer = recognizer;
      g_stt.request = request;
      g_stt.task = task;
    }
  }
}

}  // namespace

bool SpeechRecognitionSupported() {
  return true;
}

int32_t SpeechRecognitionStart(const char* lang, bool on_device_only,
                               bool interim_results,
                               laufey_speech_recognition_event_fn callback,
                               void* user_data) {
  if (!callback)
    return LAUFEY_SPEECH_FAILED;

  uint64_t gen = 0;
  std::string lang_str = lang ? std::string(lang) : std::string();
  {
    std::lock_guard<std::mutex> lock(g_stt_mutex);
    TearDownSessionLocked();
    g_stt.generation++;
    gen = g_stt.generation;
    g_stt.callback = callback;
    g_stt.user_data = user_data;
    g_stt.active = true;
  }

  SFSpeechRecognizerAuthorizationStatus auth =
      [SFSpeechRecognizer authorizationStatus];
  if (auth == SFSpeechRecognizerAuthorizationStatusAuthorized) {
    dispatch_async(dispatch_get_main_queue(), ^{
      BeginCaptureOnAuthorized(gen, lang_str, on_device_only, interim_results);
    });
    return LAUFEY_SPEECH_DONE;
  }

  if (auth == SFSpeechRecognizerAuthorizationStatusDenied ||
      auth == SFSpeechRecognizerAuthorizationStatusRestricted) {
    dispatch_async(dispatch_get_main_queue(), ^{
      EmitEvent(gen,
                "{\"type\":\"error\",\"code\":\"permission_denied\","
                "\"message\":\"Speech recognition permission was denied or "
                "restricted\"}");
      std::lock_guard<std::mutex> lock(g_stt_mutex);
      if (g_stt.generation == gen)
        TearDownSessionLocked();
    });
    return LAUFEY_SPEECH_DONE;
  }

  [SFSpeechRecognizer requestAuthorization:^(
                          SFSpeechRecognizerAuthorizationStatus status) {
    dispatch_async(dispatch_get_main_queue(), ^{
      if (status != SFSpeechRecognizerAuthorizationStatusAuthorized) {
        EmitEvent(gen, "{\"type\":\"error\",\"code\":\"permission_denied\","
                       "\"message\":\"Speech recognition permission was "
                       "denied\"}");
        std::lock_guard<std::mutex> lock(g_stt_mutex);
        if (g_stt.generation == gen)
          TearDownSessionLocked();
        return;
      }
      BeginCaptureOnAuthorized(gen, lang_str, on_device_only, interim_results);
    });
  }];
  return LAUFEY_SPEECH_DONE;
}

void SpeechRecognitionStop() {
  laufey_speech_recognition_event_fn cb = nullptr;
  void* ud = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_stt_mutex);
    if (!g_stt.active)
      return;
    cb = g_stt.callback;
    ud = g_stt.user_data;
    TearDownSessionLocked();
  }
  if (cb)
    cb(ud, "{\"type\":\"end\"}");
}

char* SpeechRecognitionLocalesJson() {
  @autoreleasepool {
    NSSet<NSLocale*>* locales = [SFSpeechRecognizer supportedLocales];
    std::string out = "[";
    bool first = true;
    for (NSLocale* loc in locales) {
      NSString* ident = loc.localeIdentifier;
      if (!ident)
        continue;
      if (!first)
        out.push_back(',');
      first = false;
      out += JsonEscape(std::string(ident.UTF8String));
    }
    out.push_back(']');
    char* copy = static_cast<char*>(std::malloc(out.size() + 1));
    if (copy)
      std::memcpy(copy, out.c_str(), out.size() + 1);
    return copy;
  }
}

}  // namespace laufey_common
