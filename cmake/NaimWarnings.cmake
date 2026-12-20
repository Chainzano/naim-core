# naim_enable_strict_warnings(<target>)
#
# Compiles <target> with the warnings of the NAIM code. The installed package
# gives this function to its consumers.
function(naim_enable_strict_warnings target_name)
  if(MSVC)
    target_compile_options(${target_name} PRIVATE /W4)
  else()
    target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
endfunction()
