#include "crutis_ffi.h"

_Static_assert(sizeof(RutisBytes) == sizeof(uint8_t *) + 2 * sizeof(size_t),
               "RutisBytes layout must match #[repr(C)] ABI");

typedef int crutis_ffi_translation_unit_anchor;
