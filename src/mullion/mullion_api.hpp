#pragma once

// private to the matching set of Mullion DLLs
#if defined(MULLION_BUILD)
#define MULLION_API __declspec(dllexport)
#elif defined(MULLION_IMPORT)
#define MULLION_API __declspec(dllimport)
#else
#define MULLION_API
#endif
