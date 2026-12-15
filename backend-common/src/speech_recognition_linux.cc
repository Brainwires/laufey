// Copyright 2026 the Denext authors. MIT license.
//
// Linux speech recognition stub (API 71): Linux has no uniform OS-level
// speech-to-text daemon; reports unsupported cleanly.

#include "laufey_speech_recognition.h"

#include <cstdlib>
#include <cstring>

namespace laufey_common {

bool SpeechRecognitionSupported() {
  return false;
}

int32_t SpeechRecognitionStart(const char* /*lang*/, bool /*on_device_only*/,
                               bool /*interim_results*/,
                               laufey_speech_recognition_event_fn /*callback*/,
                               void* /*user_data*/) {
  return LAUFEY_SPEECH_UNSUPPORTED;
}

void SpeechRecognitionStop() {}

char* SpeechRecognitionLocalesJson() {
  const char* empty = "[]";
  char* copy = static_cast<char*>(std::malloc(3));
  if (copy)
    std::memcpy(copy, empty, 3);
  return copy;
}

}  // namespace laufey_common
