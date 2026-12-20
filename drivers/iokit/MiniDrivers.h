/*
 * Stand-ins for Apple's closed kernel extensions: just enough of each for the stock Darwin
 * user space to work on a machine without Apple hardware. The platform expert
 * (GenericARMPE) starts them once the registry is up.
 *
 *   MiniIOSurface.cpp              IOSurface: pixel buffers shared between processes
 *     MiniIOSurfaceUserClient.cpp  ... and what processes call to make, find, lock and share them
 *     MiniIOSurfaceEvent.cpp       ... and the shared events processes signal each other with
 *   MiniIOMobileFramebuffer.cpp    IOMobileFramebuffer: the display (the boot framebuffer)
 *     MiniIOMobileFramebufferUserClient.cpp  ... and what the window server calls (swaps, vsync)
 *   MiniIOAccelerator.cpp          IOAcceleratorES: the accelerator CoreAnimation waits for (Metal's plug-in)
 *   MiniAppleKeyStore.cpp          AppleKeyStore: the keybag of a device without a passcode
 *   MiniIONetworkStack.cpp         IONetworkStack: what configd's interface namer waits for
 *   MiniIOReport.cpp               IOReportHub: what libIOReport reads the drivers' reports through
 *   MiniFairPlay.cpp               FairPlay's service as adid reaches for it, with nothing behind it
 *   MiniIOHIDResource.cpp          IOHIDResource: the virtual HID devices user space makes
 */
#ifndef _IOKIT_MINIDRIVERS_H
#define _IOKIT_MINIDRIVERS_H

#include <IOKit/IOService.h>

void MiniIOSurfaceStart(IOService * provider);
void MiniIOMobileFramebufferStart(IOService * provider);
void MiniIOAcceleratorStart(IOService * provider);   /* (by the framebuffer, once it is up) */
void MiniAppleKeyStoreStart(void);
void MiniIONetworkStackStart(void);
void MiniFairPlayStart(void);
void MiniIOHIDResourceStart(void);
void MiniIOReportStart(void);

/* Metal's step 2 reads exactly these two, in this order, off this service (docs/metal.md 1). */
#define kAcceleratorPluginNameKey      "MetalPluginName"
#define kAcceleratorPluginClassNameKey "MetalPluginClassName"
/* ... and the only values they take here: Arcturus Engine's plug-in (graphics/arcturus).
 * Keep kAcceleratorPluginName as "DarwinMetal" so existing flashed system volumes (/System/Library/Extensions/DarwinMetal.bundle)
 * resolve via /darwin/lib/DarwinMetal.bundle -> ArcturusEngine.bundle and instantiate ArcturusDevice. */
#define kAcceleratorPluginName         "DarwinMetal"
#define kAcceleratorPluginClassName    "ArcturusDevice"

#endif /* _IOKIT_MINIDRIVERS_H */
