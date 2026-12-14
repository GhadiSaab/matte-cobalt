// A test double for the Evergreen entry point. Check Starboard lifecycle
// ordering even when the shell repeats visibility and suspend notifications.
#include <cassert>
#include "starboard/event.h"

extern "C" void SbEventHandle(const SbEvent* event) {
    static const SbEventType expected[] = {
        kSbEventTypeStart, kSbEventTypeBlur, kSbEventTypeConceal,
        kSbEventTypeFreeze, kSbEventTypeUnfreeze, kSbEventTypeReveal,
        kSbEventTypeFocus, kSbEventTypeBlur, kSbEventTypeConceal,
        kSbEventTypeFreeze, kSbEventTypeStop,
    };
    static unsigned i = 0;
    assert(i < sizeof(expected) / sizeof(*expected));
    assert(event->type == expected[i++]);
}
