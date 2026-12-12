#pragma once

#if defined(__cpp_exceptions) || defined(__EXCEPTIONS) || defined(_CPPUNWIND)
#error "This translation unit must be compiled with -fno-exceptions"
#endif
