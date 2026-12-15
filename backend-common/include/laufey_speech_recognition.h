// Copyright 2026 the Denext authors. MIT license.
//
// Native OS speech-to-text recognition (API 71):
//   - macOS: Speech.framework (SFSpeechRecognizer + AVAudioEngine)
//   - Windows: WinRT Windows::Media::SpeechRecognition::SpeechRecognizer
//   - Linux: unsupported (returns false / LAUFEY_SPEECH_UNSUPPORTED)

#ifndef LAUFEY_SPEECH_RECOGNITION_H_
#define LAUFEY_SPEECH_RECOGNITION_H_

#include "laufey.h"

#include <cstdint>

namespace laufey_common {

// Whether this OS has a native speech recognition backend.
bool SpeechRecognitionSupported();

// Start a live speech recognition session. `lang` (BCP-47, may be nullptr/""
// for system default), `on_device_only` forces on-device recognition when
// supported, `interim_results` streams partial results before finalization.
// Returns LAUFEY_SPEECH_DONE (0) when started, LAUFEY_SPEECH_UNSUPPORTED or
// LAUFEY_SPEECH_FAILED on immediate refusal.
int32_t SpeechRecognitionStart(const char* lang, bool on_device_only,
                               bool interim_results,
                               laufey_speech_recognition_event_fn callback,
                               void* user_data);

// Stop any active recognition session (safe to call from any thread).
void SpeechRecognitionStop();

// Heap-allocated UTF-8 JSON array of supported BCP-47 locale strings (caller
// frees with free()), or strdup("[]") when unsupported.
char* SpeechRecognitionLocalesJson();

}  // namespace laufey_common

#endif  // LAUFEY_SPEECH_RECOGNITION_H_
