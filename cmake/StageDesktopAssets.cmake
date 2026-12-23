cmake_minimum_required(VERSION 3.25)

# Windows and Linux share one generated Assets tree per build variant.
# copy_directory alone leaves files behind when an asset is removed or renamed.
if(NOT IS_DIRECTORY "${SOURCE}" OR NOT IS_ABSOLUTE "${BIN}" OR NOT IS_ABSOLUTE "${OUTPUT_ROOT}")
    message(FATAL_ERROR "Invalid desktop asset directories")
endif()
file(REAL_PATH "${SOURCE}" source)
file(MAKE_DIRECTORY "${BIN}")
file(REAL_PATH "${OUTPUT_ROOT}" root)
file(REAL_PATH "${BIN}" bin_dir)
set(dest "${bin_dir}/Assets")
cmake_path(IS_PREFIX root "${dest}" NORMALIZE inside)
cmake_path(IS_PREFIX source "${dest}" NORMALIZE nested)
cmake_path(IS_PREFIX dest "${source}" NORMALIZE contains)
if(NOT inside OR nested OR contains OR IS_SYMLINK "${dest}" OR dest STREQUAL root)
    message(FATAL_ERROR "Unsafe desktop asset staging path: ${BIN}/Assets")
endif()

# Only move obsolete entries aside. Keep the original files in the build
# tree and never delete the source or a caller-supplied directory.
file(GLOB_RECURSE staged LIST_DIRECTORIES true RELATIVE "${dest}" "${dest}/*")
foreach(path IN LISTS staged)
    if(NOT EXISTS "${dest}/${path}" AND NOT IS_SYMLINK "${dest}/${path}")
        continue() # A parent directory was already moved.
    endif()
    if(NOT EXISTS "${source}/${path}" OR IS_SYMLINK "${dest}/${path}" OR
       (IS_DIRECTORY "${source}/${path}" AND NOT IS_DIRECTORY "${dest}/${path}") OR
       (IS_DIRECTORY "${dest}/${path}" AND NOT IS_DIRECTORY "${source}/${path}"))
        if(NOT DEFINED retired)
            string(RANDOM LENGTH 12 nonce)
            set(retired "${CMAKE_CURRENT_BINARY_DIR}/previous-assets-${nonce}")
        endif()
        cmake_path(GET path PARENT_PATH parent)
        file(MAKE_DIRECTORY "${retired}/${parent}")
        file(RENAME "${dest}/${path}" "${retired}/${path}")
    endif()
endforeach()
execute_process(COMMAND "${CMAKE_COMMAND}" -E copy_directory "${source}" "${dest}"
                COMMAND_ERROR_IS_FATAL ANY)
