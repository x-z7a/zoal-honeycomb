#pragma once
//
// The X-Plane 12 plugin API functions this plugin calls, declared by hand: the
// repo ships the XPLM link libraries (Libraries/) without the SDK headers. Add
// an entry point here when the code needs one.

extern "C" {

// --- opaque handles / enums (SDK: XPLMDefs.h, XPLMDataAccess.h,
// --- XPLMUtilities.h, XPLMMenus.h) ---

typedef int XPLMPluginID;      // XPLMDefs.h:148
typedef void* XPLMDataRef;     // XPLMDataAccess.h:88
typedef int XPLMDataTypeID;    // XPLMDataAccess.h:125
typedef void* XPLMMenuID;      // XPLMMenus.h:83
typedef int XPLMMenuCheck;     // XPLMMenus.h:75 (xplm_Menu_NoCheck=0, _Unchecked=1, _Checked=2)
typedef void* XPLMCommandRef;  // XPLMUtilities.h:724
typedef int XPLMCommandPhase;  // XPLMUtilities.h:709 (xplm_CommandBegin=0, _Continue=1, _End=2)

// --- callback types (SDK: XPLMProcessing.h:94, XPLMUtilities.h:739,
// --- XPLMMenus.h:93) ---

typedef float (*XPLMFlightLoop_f)(float inElapsedSinceLastCall,
                                  float inElapsedTimeSinceLastFlightLoop,
                                  int inCounter, void* inRefcon);
typedef int (*XPLMCommandCallback_f)(XPLMCommandRef inCommand, XPLMCommandPhase inPhase,
                                     void* inRefcon);
typedef void (*XPLMMenuHandler_f)(void* inMenuRef, void* inItemRef);

// --- data refs (XPLMDataAccess.h) ---

XPLMDataRef XPLMFindDataRef(const char* inName);
XPLMDataTypeID XPLMGetDataRefTypes(XPLMDataRef inDataRef);
int XPLMGetDatai(XPLMDataRef inDataRef);
void XPLMSetDatai(XPLMDataRef inDataRef, int inValue);
float XPLMGetDataf(XPLMDataRef inDataRef);
void XPLMSetDataf(XPLMDataRef inDataRef, float inValue);
double XPLMGetDatad(XPLMDataRef inDataRef);
// inOffset/inMax are the element index and count for the array getters; a nil
// outValues returns the array size (Go: goplane probes length with nil/0/0).
int XPLMGetDatavi(XPLMDataRef inDataRef, int* outValues, int inOffset, int inMax);
int XPLMGetDatavf(XPLMDataRef inDataRef, float* outValues, int inOffset, int inMax);
// A nil outValue returns the value's size in bytes (Go: goplane's GetString
// probes with nil/0/0, then reads `length` bytes).
int XPLMGetDatab(XPLMDataRef inDataRef, void* outValue, int inOffset, int inMaxBytes);

// --- commands (XPLMUtilities.h) ---

XPLMCommandRef XPLMFindCommand(const char* inName);
XPLMCommandRef XPLMCreateCommand(const char* inName, const char* inDescription);
// inBefore: 1 = handler runs before the default handler (goplane maps
// hold=true → inBefore=1, hold=false → 0).
void XPLMRegisterCommandHandler(XPLMCommandRef inCommand, XPLMCommandCallback_f inHandler,
                                int inBefore, void* inRefcon);
void XPLMCommandOnce(XPLMCommandRef inCommand);
void XPLMCommandBegin(XPLMCommandRef inCommand);
void XPLMCommandEnd(XPLMCommandRef inCommand);

// --- menus (XPLMMenus.h) ---

XPLMMenuID XPLMFindPluginsMenu(void);
XPLMMenuID XPLMCreateMenu(const char* inName, XPLMMenuID inParentMenu, int inParentItem,
                           XPLMMenuHandler_f inHandler, void* inMenuRef);
// inDeprecatedAndIgnored is always ignored by X-Plane (goplane passes 0/false).
int XPLMAppendMenuItem(XPLMMenuID inMenu, const char* inItemName, void* inItemRef,
                       int inDeprecatedAndIgnored);
void XPLMAppendMenuSeparator(XPLMMenuID inMenu);
void XPLMCheckMenuItem(XPLMMenuID inMenu, int index, XPLMMenuCheck inCheck);

// --- processing (XPLMProcessing.h) ---

void XPLMRegisterFlightLoopCallback(XPLMFlightLoop_f inFlightLoop, float inInterval,
                                    void* inRefcon);
void XPLMUnregisterFlightLoopCallback(XPLMFlightLoop_f inFlightLoop, void* inRefcon);

// --- utilities (XPLMUtilities.h) ---

void XPLMSpeakString(const char* inMessage);
// Fills a buffer of at least 512 chars with the X-System folder path (with a
// trailing separator; goplane's GetSystemPath mallocs 512).
void XPLMGetSystemPath(char* outSystemPath);
// Appends one line to X-Plane's Log.txt (goplane: utilities.DebugString).
void XPLMDebugString(const char* inString);
void XPLMEnableFeature(const char* inFeature, int inEnable);

// XPLMGetScreenSize: the size of X-Plane's main window in boxels.
void XPLMGetScreenSize(int* outWidth, int* outHeight);

}  // extern "C"

#include <utility>

namespace zoal {
namespace xplane {

// (width, height) of X-Plane's main window in boxels.
inline std::pair<int, int> ScreenSize() {
    int width = 0;
    int height = 0;
    XPLMGetScreenSize(&width, &height);
    return {width, height};
}

}  // namespace xplane
}  // namespace zoal

