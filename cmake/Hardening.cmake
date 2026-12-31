# Compiler hardening for the whole program, third-party code included. Set in
# the build rather than left to the distribution's compiler defaults, because
# those differ: Ubuntu's GCC turns most of this on by itself, Fedora's doesn't,
# and the root helper must not depend on which one built it.
# packaging/check-installed-package.sh checks the result in the built packages.
include(CheckPIESupported)
check_pie_supported(LANGUAGES CXX)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

add_compile_options(-fstack-protector-strong -fstack-clash-protection)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
    add_compile_options(-fcf-protection)
endif()
# Fortify needs optimization, and glibc warns when it is asked for without.
add_compile_options(
    $<$<NOT:$<CONFIG:Debug>>:-U_FORTIFY_SOURCE>
    $<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=3>
)
add_link_options(-Wl,-z,relro -Wl,-z,now)
