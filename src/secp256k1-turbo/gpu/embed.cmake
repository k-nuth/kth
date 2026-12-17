# Concatenates the kernel core and the Metal entry point into a C++ raw
# string literal, so the Metal runtime can compile the kernel from source.
# EXTRA_CORE and EXTRA_ENTRY, when given, are one more kernel that follows the
# core and its entry point: the include of the core is taken out of it, since
# the core is already above it in the same source.
file(READ "${CORE}" core)
file(READ "${ENTRY}" entry)
set(extra "")
if (EXTRA_CORE)
    file(READ "${EXTRA_CORE}" extra_core)
    string(REPLACE "#include \"kernel_core.h\"" "" extra_core "${extra_core}")
    file(READ "${EXTRA_ENTRY}" extra_entry)
    set(extra "${extra_core}\n${extra_entry}\n")
endif()
file(WRITE "${OUT}" "R\"KTHMSL(#include <metal_stdlib>\nusing namespace metal;\n${core}\n${entry}\n${extra})KTHMSL\"\n")
