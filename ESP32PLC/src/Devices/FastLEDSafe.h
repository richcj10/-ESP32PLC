#pragma once
// FastLED (master) declares enumerators named ERROR / DEBUG / LOG; Devices/Log.h
// defines those as macros. Hide the macros while FastLED's headers are parsed.
#pragma push_macro("ERROR")
#pragma push_macro("LOG")
#pragma push_macro("NOTIFY")
#pragma push_macro("DEBUG")
#undef ERROR
#undef LOG
#undef NOTIFY
#undef DEBUG
#include <FastLED.h>
#pragma pop_macro("DEBUG")
#pragma pop_macro("NOTIFY")
#pragma pop_macro("LOG")
#pragma pop_macro("ERROR")
