# Builds one private UAM worker object: the whole uamlib archive and the worker
# shim are partially linked together, then every strong global symbol except
# the shim exports (PREFIX regex) is made local. Weak symbols stay global so
# COMDAT groups keep working at the final link.
#
#   cmake -DLD=... -DNM=... -DOBJCOPY=... -DARCHIVE=libuamlib.a
#         "-DSHIM_OBJECT=/path/shim.o" -DPREFIX="^gta4_uamw1_" -DOUT=out.o
#         -P gta4_uam_worker_localize.cmake

execute_process(
    COMMAND "${LD}" -r -o "${OUT}" --whole-archive "${ARCHIVE}" --no-whole-archive
            "${SHIM_OBJECT}"
    RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "gta4_uam_worker_localize: ld -r failed (${rc})")
endif()
execute_process(COMMAND "${NM}" --defined-only "${OUT}" OUTPUT_VARIABLE symbols RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "gta4_uam_worker_localize: nm failed (${rc})")
endif()
string(REPLACE "\n" ";" lines "${symbols}")
set(localize "")
set(count 0)
foreach(line IN LISTS lines)
    if(line MATCHES "^[0-9a-fA-F]+ ([TDBRGS]) (.+)$")
        set(name "${CMAKE_MATCH_2}")
        if(NOT name MATCHES "${PREFIX}")
            string(APPEND localize "${name}\n")
            math(EXPR count "${count} + 1")
        endif()
    endif()
endforeach()
file(WRITE "${OUT}.localize.txt" "${localize}")
execute_process(
    COMMAND "${OBJCOPY}" "--localize-symbols=${OUT}.localize.txt" "${OUT}"
    RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "gta4_uam_worker_localize: objcopy failed (${rc})")
endif()
message(STATUS "gta4_uam_worker_localize: ${count} symbols localized in ${OUT}")
