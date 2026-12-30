// Wwise registers a callback on the engine object before creating a player.
#include <SLES/OpenSLES.h>
#include <stddef.h>

#define PASSED 0x600d  // guest_tests.cpp

static void OnObjectEvent(SLObjectItf caller, const void* context, SLuint32 event,
                          SLresult result, SLuint32 param, void* interface) {}

int Java_test_opensles_1object_1callback(void) {
    SLObjectItf object;
    SLEngineItf engine;
    if (slCreateEngine(&object, 0, NULL, 0, NULL, NULL) != SL_RESULT_SUCCESS) {
        return __LINE__;
    }
    int result = PASSED;
    if ((*object)->Realize(object, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS) {
        result = __LINE__;
    } else if ((*object)->GetInterface(object, SL_IID_ENGINE, &engine) != SL_RESULT_SUCCESS) {
        result = __LINE__;
    } else if ((*object)->RegisterCallback(object, OnObjectEvent, &engine) != SL_RESULT_SUCCESS) {
        result = __LINE__;
    } else if ((*object)->RegisterCallback(object, NULL, NULL) != SL_RESULT_SUCCESS) {
        result = __LINE__;
    }
    (*object)->Destroy(object);
    return result;
}
