// A test double for the Evergreen entry point. Check Starboard lifecycle
// ordering even when the shell repeats visibility and suspend notifications.
#include <cassert>
#include <cstring>
#include "starboard/event.h"

// How many events came, for the host's test.
extern "C" {
unsigned engine_events = 0;
}

extern "C" void SbEventHandle(const SbEvent* event) {
    static const SbEventType expected[] = {
        kSbEventTypeStart, kSbEventTypeBlur, kSbEventTypeConceal,
        kSbEventTypeFreeze, kSbEventTypeUnfreeze, kSbEventTypeReveal,
        kSbEventTypeFocus, kSbEventTypeWindowSizeChanged, kSbEventTypeLink,
        kSbEventTypeBlur, kSbEventTypeConceal,
        kSbEventTypeFreeze, kSbEventTypeStop,
    };
    if (event->type == kSbEventTypeWindowSizeChanged) {
        auto* data = static_cast<SbEventWindowSizeChangedData*>(event->data);
        assert(data->size.video_pixel_ratio == 2 && data->size.width == 1920);
    }
    if (event->type == kSbEventTypeLink)
        assert(!strcmp(static_cast<const char*>(event->data), "https://www.youtube.com/tv"));
    unsigned& i = engine_events;
    assert(i < sizeof(expected) / sizeof(*expected));
    assert(event->type == expected[i++]);
}
