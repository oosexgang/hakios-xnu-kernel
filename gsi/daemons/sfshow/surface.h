/*
 * Darwin GSI: what sfshow.c takes of libandroid's surface control (Android 10 and newer), declared here.
 *
 * The NDK's android/surface_control.h is not C in every version: r27's gives ASurfaceTransaction_setGeometry() and
 * _setCrop() C++ references, and a C file that includes it does not compile. The functions are C's and the same in all of
 * them -- a reference is passed as a pointer is.
 */
#ifndef _GSI_SFSHOW_SURFACE_H_
#define _GSI_SFSHOW_SURFACE_H_

#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <android/rect.h>
#include <stdint.h>

typedef struct ASurfaceControl ASurfaceControl;
typedef struct ASurfaceTransaction ASurfaceTransaction;
typedef struct ASurfaceTransactionStats ASurfaceTransactionStats;
typedef void (*ASurfaceTransaction_OnComplete)(void *context, ASurfaceTransactionStats *stats);

/* (both enumerations are a signed byte wide) */
#define ASURFACE_TRANSACTION_VISIBILITY_HIDE            ((int8_t)0)
#define ASURFACE_TRANSACTION_VISIBILITY_SHOW            ((int8_t)1)
#define ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE        ((int8_t)2)

ASurfaceControl *ASurfaceControl_createFromWindow(ANativeWindow *parent, const char *name);
ASurfaceTransaction *ASurfaceTransaction_create(void);
void ASurfaceTransaction_delete(ASurfaceTransaction *t);
void ASurfaceTransaction_apply(ASurfaceTransaction *t);
void ASurfaceTransaction_setOnComplete(ASurfaceTransaction *t, void *context, ASurfaceTransaction_OnComplete func);
void ASurfaceTransaction_setVisibility(ASurfaceTransaction *t, ASurfaceControl *layer, int8_t visibility);
void ASurfaceTransaction_setZOrder(ASurfaceTransaction *t, ASurfaceControl *layer, int32_t z);
void ASurfaceTransaction_setBuffer(ASurfaceTransaction *t, ASurfaceControl *layer, AHardwareBuffer *buffer, int fence);
void ASurfaceTransaction_setGeometry(ASurfaceTransaction *t, ASurfaceControl *layer, const ARect *source,
    const ARect *destination, int32_t transform);
void ASurfaceTransaction_setBufferTransparency(ASurfaceTransaction *t, ASurfaceControl *layer, int8_t transparency);
int ASurfaceTransactionStats_getPresentFenceFd(ASurfaceTransactionStats *stats);

#endif /* _GSI_SFSHOW_SURFACE_H_ */
