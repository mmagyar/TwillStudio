set(vita_packaging "${CMAKE_CURRENT_SOURCE_DIR}/packaging/vita")
set(vita_licenses "${CMAKE_CURRENT_BINARY_DIR}/vita-licenses")
set(vita_files
  "${vita_packaging}/sce_sys/icon0.png" sce_sys/icon0.png
  "${vita_packaging}/sce_sys/livearea/contents/bg.png" sce_sys/livearea/contents/bg.png
  "${vita_packaging}/sce_sys/livearea/contents/startup.png" sce_sys/livearea/contents/startup.png
  "${vita_packaging}/sce_sys/livearea/contents/template.xml" sce_sys/livearea/contents/template.xml
  "${vita_packaging}/SDL2-LICENSE.txt" licenses/LICENSE.sdl2.txt)

set(vita_license_outputs)
foreach(component IN ITEMS twillstudio factory-kit eurorack stmlib pugixml inter-font barlow-condensed-font dr_wav dr_flac)
  set(notice "LICENSE.${component}.txt")
  list(APPEND vita_license_outputs "${vita_licenses}/${notice}")
  list(APPEND vita_files "${vita_licenses}/${notice}" "licenses/${notice}")
endforeach()
add_custom_command(
  OUTPUT ${vita_license_outputs}
  COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/tools/copy-licenses.sh" "${vita_licenses}"
  DEPENDS tools/copy-licenses.sh LICENSE assets/factory/LICENSE third_party/eurorack/LICENSE
          third_party/eurorack/stmlib/LICENSE third_party/pugixml/LICENSE.md third_party/fonts/inter/LICENSE.txt
          third_party/fonts/barlow-condensed/OFL.txt third_party/dr_libs/dr_wav.h third_party/dr_libs/dr_flac.h
  VERBATIM)

set(vita_cheatsheet "${CMAKE_CURRENT_SOURCE_DIR}/build/cheatsheet/Twill-Studio-Cheat-Sheet.pdf")
if(EXISTS "${vita_cheatsheet}")
  list(APPEND vita_files "${vita_cheatsheet}" Twill-Studio-Cheat-Sheet.pdf)
endif()

set(vita_version_parts)
foreach(part IN ITEMS MAJOR MINOR)
  set(number "${PROJECT_VERSION_${part}}")
  if(number LESS 10)
    string(PREPEND number "0")
  endif()
  list(APPEND vita_version_parts "${number}")
endforeach()
list(JOIN vita_version_parts "." vita_version)

target_link_libraries(twill PRIVATE ScePower_stub)
vita_create_self(twill.self twill)
option(TWILL_VITA3K_WARMUP "Exercise the Safe renderer once at startup for Vita3K" OFF)
if(TWILL_VITA3K_WARMUP)
  target_compile_definitions(twill PRIVATE TWILL_VITA3K_WARMUP=1)
endif()

option(TWILL_VITA_DEV "Build the isolated Vita benchmark controller" OFF)
if(TWILL_VITA_DEV)
  target_compile_definitions(twill_core PUBLIC TWILL_VITA_DEV=1)
  set(TWILL_DEV_BUILD 0 CACHE STRING "Dev executable generation")
  set_source_files_properties(src/platform/vita/Update.cpp PROPERTIES COMPILE_DEFINITIONS "TWILL_DEV_BUILD=${TWILL_DEV_BUILD}")
  target_sources(twill PRIVATE src/platform/vita/Dev.cpp src/platform/vita/Diagnostics.cpp src/platform/vita/Update.cpp)
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/update.pub")
    list(APPEND vita_files "${CMAKE_CURRENT_SOURCE_DIR}/update.pub" update.pub)
  endif()
  target_link_libraries(twill PRIVATE sodium z SceNet_stub SceAppMgr_stub)
  list(APPEND vita_files "${vita_packaging}/libsodium-LICENSE.txt" licenses/LICENSE.libsodium.txt)
  vita_create_vpk(TwillDev.vpk TWLD00001 twill.self NAME "Twill Studio Dev" VERSION "${vita_version}" FILE ${vita_files})
else()
  vita_create_vpk(TwillStudio.vpk TWIL00001 twill.self NAME "Twill Studio" VERSION "${vita_version}" FILE ${vita_files})
endif()
