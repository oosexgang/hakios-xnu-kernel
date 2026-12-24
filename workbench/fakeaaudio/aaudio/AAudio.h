/*
 * As much of Android's AAudio as darwin-audiod asks for (gsi/daemons/audiod/audiod.c), for the build machine: the names and the
 * numbers of its public interface. What stands behind them is the test's (workbench/audiod_test.c).
 */
#ifndef FAKE_AAUDIO_H
#define FAKE_AAUDIO_H

#include <stdint.h>

typedef struct AAudioStream AAudioStream;
typedef struct AAudioStreamBuilder AAudioStreamBuilder;
typedef int32_t aaudio_result_t, aaudio_data_callback_result_t;
typedef aaudio_data_callback_result_t (*AAudioStream_dataCallback)(AAudioStream *, void *, void *, int32_t);
typedef void (*AAudioStream_errorCallback)(AAudioStream *, void *, aaudio_result_t);

enum { AAUDIO_OK = 0, AAUDIO_ERROR_DISCONNECTED = -899, AAUDIO_CALLBACK_RESULT_CONTINUE = 0 };
enum { AAUDIO_DIRECTION_OUTPUT, AAUDIO_DIRECTION_INPUT };
enum { AAUDIO_FORMAT_PCM_I16 = 1, AAUDIO_FORMAT_PCM_FLOAT = 2 };
enum { AAUDIO_SHARING_MODE_EXCLUSIVE, AAUDIO_SHARING_MODE_SHARED };
enum { AAUDIO_PERFORMANCE_MODE_NONE = 10, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY = 12 };
enum { AAUDIO_INPUT_PRESET_VOICE_RECOGNITION = 6, AAUDIO_USAGE_MEDIA = 1, AAUDIO_CONTENT_TYPE_MUSIC = 2 };

const char *AAudio_convertResultToText(aaudio_result_t result);
aaudio_result_t AAudio_createStreamBuilder(AAudioStreamBuilder **builder);
void AAudioStreamBuilder_setDirection(AAudioStreamBuilder *b, int32_t direction);
void AAudioStreamBuilder_setSampleRate(AAudioStreamBuilder *b, int32_t rate);
void AAudioStreamBuilder_setChannelCount(AAudioStreamBuilder *b, int32_t channels);
void AAudioStreamBuilder_setFormat(AAudioStreamBuilder *b, int32_t format);
void AAudioStreamBuilder_setSharingMode(AAudioStreamBuilder *b, int32_t mode);
void AAudioStreamBuilder_setPerformanceMode(AAudioStreamBuilder *b, int32_t mode);
void AAudioStreamBuilder_setInputPreset(AAudioStreamBuilder *b, int32_t preset);
void AAudioStreamBuilder_setUsage(AAudioStreamBuilder *b, int32_t usage);
void AAudioStreamBuilder_setContentType(AAudioStreamBuilder *b, int32_t type);
void AAudioStreamBuilder_setDataCallback(AAudioStreamBuilder *b, AAudioStream_dataCallback callback, void *user);
void AAudioStreamBuilder_setErrorCallback(AAudioStreamBuilder *b, AAudioStream_errorCallback callback, void *user);
aaudio_result_t AAudioStreamBuilder_openStream(AAudioStreamBuilder *b, AAudioStream **stream);
aaudio_result_t AAudioStreamBuilder_delete(AAudioStreamBuilder *b);
aaudio_result_t AAudioStream_requestStart(AAudioStream *s);
aaudio_result_t AAudioStream_requestStop(AAudioStream *s);
aaudio_result_t AAudioStream_close(AAudioStream *s);
int32_t AAudioStream_getSampleRate(AAudioStream *s);
int32_t AAudioStream_getChannelCount(AAudioStream *s);
int32_t AAudioStream_getFormat(AAudioStream *s);
int32_t AAudioStream_getFramesPerBurst(AAudioStream *s);
int32_t AAudioStream_getBufferSizeInFrames(AAudioStream *s);
int32_t AAudioStream_getPerformanceMode(AAudioStream *s);
int32_t AAudioStream_getSharingMode(AAudioStream *s);
int32_t AAudioStream_getXRunCount(AAudioStream *s);

#endif /* FAKE_AAUDIO_H */
