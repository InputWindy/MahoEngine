include("${MAHO_ROOT}/cmake/MahoPackage.cmake")
function(maho_platform_application target assets identifier)
    maho_desktop_package("${target}" "${assets}" "${identifier}")
endfunction()
