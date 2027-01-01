cmake_minimum_required(VERSION 3.21)
project(chitra VERSION 0.3.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
# rcc compresses a file only when that saves at least 70%, so most QML files and the
# translations were stored as plain text. Text compresses by about two thirds: worth it.
set(chitra_rcc_options --threshold 20)
set(CMAKE_AUTORCC_OPTIONS ${chitra_rcc_options})
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(BUILD_TESTING "Build tests and benchmarks" ON)

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Gui Network Qml Quick QuickControls2 DBus Concurrent)
find_package(SQLite3 REQUIRED)
# config.toml is read with toml++ (Q31), compiled into config.cpp from its headers (see
# there): a build dependency only, with no library for users to install.
find_package(tomlplusplus 3 REQUIRED)

include(cmake/BuildCommit.cmake)
chitra_build_commit(CHITRA_GIT_COMMIT "${CMAKE_SOURCE_DIR}")

# Everything but main.cpp, shared by the app and the tests, so each source
# compiles once and a new file in src/ needs no line here.
file(GLOB chitra_sources CONFIGURE_DEPENDS src/*.cpp src/*.h)
list(REMOVE_ITEM chitra_sources ${CMAKE_SOURCE_DIR}/src/main.cpp)
add_library(chitra_core STATIC ${chitra_sources})
# The command line runs once per call, the bench probe only under bin/bench, and the recording
# only when diagnostics.record asks (its hot path is a few stores either way): small code
# matters there, speed doesn't.
set_source_files_properties(src/benchprobe.cpp src/recorder.cpp src/recordprobe.cpp src/cli.cpp src/clicatalog.cpp src/cliexport.cpp src/clifetch.cpp src/cliindex.cpp src/climcp.cpp src/clipropose.cpp src/exportcontroller.cpp src/imageexporter.cpp
                            PROPERTIES COMPILE_OPTIONS -Os)
target_include_directories(chitra_core PUBLIC src)
target_link_libraries(chitra_core PUBLIC
  Qt6::Core Qt6::Gui Qt6::Network Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::DBus Qt6::Concurrent SQLite3::SQLite3)
target_include_directories(chitra_core PRIVATE
  $<TARGET_PROPERTY:tomlplusplus::tomlplusplus,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_options(chitra_core PUBLIC -Wall -Wextra)

# Zoomed viewer regions of HEIC originals decode only the grid tiles on screen (#10).
# libheif is already a runtime dependency through kimageformats, so it adds no package.
# Only its headers are used: regiondecoder.cpp opens libheif.so.1 on the first HEIC
# zoom, so startup never maps it and its codecs (~6 MB RSS, 8 shared objects).
# Without it (or < 1.19, no tile API) big HEICs stay on the display image.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(LIBHEIF QUIET IMPORTED_TARGET libheif>=1.19)
  pkg_check_modules(LIBHEIF_META QUIET IMPORTED_TARGET libheif)
endif()
if(LIBHEIF_FOUND)
  target_include_directories(chitra_core PRIVATE ${LIBHEIF_INCLUDE_DIRS})
  target_compile_definitions(chitra_core PUBLIC CHITRA_HAVE_LIBHEIF=1 CHITRA_HAVE_LIBHEIF_META=1)
elseif(LIBHEIF_META_FOUND)
  target_include_directories(chitra_core PRIVATE ${LIBHEIF_META_INCLUDE_DIRS})
  target_compile_definitions(chitra_core PUBLIC CHITRA_HAVE_LIBHEIF_META=1)
  message(STATUS "libheif < 1.19 found: zoomed HEIC regions use capped decode; HEIC EXIF extraction enabled")
else()
  message(STATUS "libheif not found: zoomed HEIC regions use capped decode")
endif()
target_compile_definitions(chitra_core PUBLIC
  CHITRA_VERSION="${PROJECT_VERSION}"
  $<$<CONFIG:Debug>:CHITRA_GUI_WATCHDOG=1>)
# One file only: on every command line, it made each commit miss ccache's direct lookup
# for the whole tree and recompile backend.cpp.
set_source_files_properties(src/buildinfo.cpp PROPERTIES
  COMPILE_DEFINITIONS CHITRA_GIT_COMMIT="${CHITRA_GIT_COMMIT}")

# Schema migrations (F0.3): share/migrations/*.sql is the single source; it is
# embedded as :/migrations/* here and shipped to chitra-sync as package data.
file(GLOB chitra_migrations CONFIGURE_DEPENDS share/migrations/*.sql)
qt_add_resources(chitra_core chitra_migrations PREFIX /migrations BASE share/migrations FILES ${chitra_migrations}
  OPTIONS ${chitra_rcc_options})

# Translations: src/i18n/*.json are embedded as :/i18n/<code>.json so adding a
# language needs no resource-file edit.
file(GLOB chitra_i18n CONFIGURE_DEPENDS src/i18n/*.json)
qt_add_resources(chitra_core chitra_i18n PREFIX /i18n BASE src/i18n FILES ${chitra_i18n}
  OPTIONS ${chitra_rcc_options})

# Offline world basemap (Natural Earth 1:10m): embedded uncompressed in .rodata so
# it is demand-paged (0 startup RSS), supports random-access tile reads without
# copying to the heap, and works regardless of install/symlink layout.
qt_add_resources(chitra_core chitra_basemap PREFIX /basemap BASE share/basemap
  FILES share/basemap/world.cbm OPTIONS --no-compress)

# Country and state outlines for the command line's --place, already compressed.
qt_add_resources(chitra_core chitra_regions PREFIX /regions BASE share/regions
  FILES share/regions/world.crg OPTIONS --no-compress)

# Its other city names, and outlines of parks, islands, lakes and coasts, already compressed.
qt_add_resources(chitra_core chitra_places PREFIX /places BASE share/places
  FILES share/places/world.cpl OPTIONS --no-compress)

# The QML, compiled once for the app and the tests that load the real Main.qml. An object
# library, so its static initializer registers the files in every executable it links into.
add_library(chitra_qml OBJECT src/resources.qrc)
target_link_libraries(chitra_qml PRIVATE Qt6::Core)

add_executable(chitra src/main.cpp)
target_link_libraries(chitra PRIVATE chitra_core chitra_qml)

# The sample library `chitra --demo` opens (#178): a trimmed copy of the CC0 pack with
# synthetic EXIF and a ready catalog, installed as data files (about 5 MB), never in the binary.
find_package(Python3 3.12 REQUIRED COMPONENTS Interpreter)  # schema.py needs sqlite3 autocommit
file(GLOB chitra_demo_inputs CONFIGURE_DEPENDS fixtures/cc0/*)
set(CHITRA_DEMO_DIR "${CMAKE_BINARY_DIR}/demo")
add_custom_command(
  OUTPUT "${CHITRA_DEMO_DIR}/catalog.db"
  COMMAND Python3::Interpreter "${CMAKE_SOURCE_DIR}/tools/demo/build_demo.py" "${CHITRA_DEMO_DIR}"
  DEPENDS tools/demo/build_demo.py scripts/qa_showcase.py sync/src/chitra_sync/schema.py
          ${chitra_demo_inputs} ${chitra_migrations}
  COMMENT "Building the demo sample library"
  VERBATIM)
add_custom_target(chitra_demo ALL DEPENDS "${CHITRA_DEMO_DIR}/catalog.db")
# `cmake --build build --target chitra` alone must leave `build/chitra --demo` working.
add_dependencies(chitra chitra_demo)
target_link_options(chitra PRIVATE $<$<CONFIG:Debug>:-rdynamic>)

if(BUILD_TESTING)
find_package(Qt6 6.5 REQUIRED COMPONENTS Test QuickTest)
enable_testing()
# Qt suites also write per-function JUnit here, read by the unexpected-skip check in
# scripts/qa.py; ctest itself only knows whole executables. Time limits belong to the
# caller (ctest --timeout): a TIMEOUT property here would override them.
set(CHITRA_TEST_REPORTS "${CMAKE_BINARY_DIR}/test-reports")
file(MAKE_DIRECTORY "${CHITRA_TEST_REPORTS}")
function(chitra_qt_test name)
  add_test(NAME ${name} COMMAND ${name} -o -,txt -o "${CHITRA_TEST_REPORTS}/${name}.xml,junitxml")
endfunction()
# chitra_tests and chitra_ui_tests: one executable per suite, holding a test class per
# domain (tests/<prefix>_<domain>.cpp) and one CTest entry per class, so the classes run side
# by side and editing a test recompiles one domain. A new domain file needs no line here:
# its CHITRA_TEST_CLASS(Name) line is what gives it an entry. A class that takes long on CI is
# declared with CHITRA_TEST_CLASS_IN_PARTS(Name, n) and gets n entries (test_runner.h).
function(chitra_test_class file class_var parts_var)
  set(declaration "^CHITRA_TEST_CLASS(\\(([A-Za-z0-9_]+)\\)|_IN_PARTS\\(([A-Za-z0-9_]+), ([2-9])\\))$")
  file(STRINGS "${file}" registration REGEX "^CHITRA_TEST_CLASS(_IN_PARTS)?\\(")
  if(NOT registration MATCHES "${declaration}")
    message(FATAL_ERROR "${file} needs exactly one CHITRA_TEST_CLASS(Name) or "
                        "CHITRA_TEST_CLASS_IN_PARTS(Name, n) line")
  endif()
  set(${class_var} "${CMAKE_MATCH_2}${CMAKE_MATCH_3}" PARENT_SCOPE)
  set(parts 1)
  if(CMAKE_MATCH_4)
    set(parts ${CMAKE_MATCH_4})
  endif()
  set(${parts_var} ${parts} PARENT_SCOPE)
endfunction()
# One CTest entry for the class, or one per part: ${name}_${k}, reporting to ${report}_${k}.xml.
# COMMAND starts with the binary and ends before the class name.
function(chitra_add_class_tests name report class parts)
  foreach(part RANGE 1 ${parts})
    set(suffix "")
    set(selection "")
    if(parts GREATER 1)
      set(suffix "_${part}")
      set(selection --part ${part}/${parts})
    endif()
    add_test(NAME ${name}${suffix}
      COMMAND ${ARGN} ${class} ${selection} -o -,txt
              -o "${CHITRA_TEST_REPORTS}/${report}${suffix}.xml,junitxml")
    set_tests_properties(${name}${suffix} PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)
  endforeach()
endfunction()
# The test files are the longest compiles. Optimizing them took most of that time, and what they
# test is optimized anyway, in chitra_core. Without Qt's definitions for QFINDTESTDATA, which name
# the checkout, ccache shares them between worktrees: use sourcePath() (tests/source_dir.h).
function(chitra_cheap_compile target)
  target_compile_options(${target} PRIVATE $<$<CONFIG:Release>:-O0>)
  set_target_properties(${target} PROPERTIES QT_SKIP_DEFAULT_TESTCASE_DIRS ON)
endfunction()
function(chitra_test_suite name prefix support)
  file(GLOB domain_files CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/tests/${prefix}_*.cpp")
  list(REMOVE_ITEM domain_files "${CMAKE_SOURCE_DIR}/tests/${prefix}_main.cpp")
  set(support_files tests/${support}.h tests/${support}.cpp tests/test_runner.cpp tests/test_runner.h
      tests/source_dir.cpp tests/source_dir.h tests/throw_trace.cpp)
  add_executable(${name} tests/${prefix}_main.cpp ${support_files} ${domain_files})
  # -rdynamic names our own frames in backtraces (tests/throw_trace.cpp prints one when an
  # allocation fails, #345), in every build type: CI runs Release.
  target_link_options(${name} PRIVATE -rdynamic)
  chitra_cheap_compile(${name})
  # These are the longest compiles. By default their moc step, and so the compile, waits until
  # chitra_core is fully built; nothing here needs anything it generates.
  set_target_properties(${name} PROPERTIES AUTOGEN_ORIGIN_DEPENDS OFF)
  foreach(file IN LISTS domain_files)
    chitra_test_class("${file}" class parts)
    get_filename_component(stem "${file}" NAME_WE)
    string(REPLACE "${prefix}_" "" domain "${stem}")
    # scripts/qa.py expects one report per entry, under this name (domain_reports).
    chitra_add_class_tests(${name}_${domain} ${name}__${domain} ${class} ${parts} ${name})
  endforeach()
endfunction()

chitra_test_suite(chitra_tests chitra_tests chitra_test_support)
target_link_libraries(chitra_tests PRIVATE chitra_core chitra_qml Qt6::Test)
if(LIBHEIF_FOUND)
  # The HEIC grid fixtures are encoded with libheif; the app itself never links it.
  target_link_libraries(chitra_tests PRIVATE PkgConfig::LIBHEIF)
endif()
# Some tests run the built binary (the command line).
add_dependencies(chitra_tests chitra_demo chitra)

chitra_test_suite(chitra_ui_tests ui_tests ui_test_support)
# QuickTest only for qWaitForPolish; the app doesn't link it.
target_link_libraries(chitra_ui_tests PRIVATE chitra_core chitra_qml Qt6::Test Qt6::QuickTest)
add_dependencies(chitra_ui_tests chitra_demo)
# For the paced run (CHITRA_TEST_PACE_MS, docs/qa.md): Qt has no public way to hold an input event back.
set(QT_NO_PRIVATE_MODULE_WARNING ON) # only a test binary uses it, built and run with the same Qt
find_package(Qt6 QUIET COMPONENTS GuiPrivate)
if(TARGET Qt6::GuiPrivate)
  target_link_libraries(chitra_ui_tests PRIVATE Qt6::GuiPrivate)
endif()
# The gesture tests replay wheel or touchpad input in real time and assert on the speed the
# app measured, which a busy CPU distorts: they run alone.
set_tests_properties(chitra_ui_tests_gestures PROPERTIES RUN_SERIAL ON)
# The same suite's pixel-sampling tests on a 2x display (the whole suite takes ~2 min more than
# this subset). Their capture-to-pixel maths must not assume a 1:1 backing buffer. The binary
# finds each function's class and writes one report per class (chitra_ui_tests_hidpi__Class.xml).
add_test(NAME chitra_ui_tests_hidpi
  COMMAND chitra_ui_tests -o -,txt -o "${CHITRA_TEST_REPORTS}/chitra_ui_tests_hidpi.xml,junitxml"
    delayedGridThumbnailKeepsPlaceholderThenShowsCorrectPixels compressedYearKeepsPreviewOffline
    dragOutPlaceholderWhileDownloading mapVerticalDragNeverExposesOutsideWorldPixels
    mapWheelZoomKeepsPixelsWhileReplacementTilesWait viewerZoomsAtCursorAndPans
    videoAndLivePhotoViewerPlayback demoModeShowsSamplesReadOnly
    uploadDropPasteImportAndUndoInTheWindow icloudAuthSyncBannerAndMediaBadges mapZoomControlsAlignAndWork
    mapViewClusterZoomDrawerAndViewerRoundTrip mapViewLightThemeBasemap
    infoDrawerMapRequestsOnlyTilesAroundThePhoto viewerStepsOntoNeighboursReadAhead)
set_tests_properties(chitra_ui_tests_hidpi PROPERTIES
  ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=2"
  LABELS "hidpi")

# The dispatcher itself, on two small classes of its own.
add_executable(chitra_test_runner_tests tests/test_runner_tests.cpp tests/test_runner.cpp tests/test_runner.h)
target_link_libraries(chitra_test_runner_tests PRIVATE Qt6::Test)
chitra_qt_test(chitra_test_runner_tests)

# Single instance (F0.5): real second processes on a private session bus.
add_executable(chitra_single_instance_tests tests/single_instance_tests.cpp tests/test_runner.cpp
               tests/test_runner.h tests/source_dir.cpp tests/source_dir.h)
target_link_libraries(chitra_single_instance_tests PRIVATE chitra_core Qt6::Test)
chitra_cheap_compile(chitra_single_instance_tests)
add_dependencies(chitra_single_instance_tests chitra) # `chitra export`, `show`, `propose` and `index --fetch` against a running app
find_program(DBUS_RUN_SESSION dbus-run-session)
set(chitra_single_instance_command chitra_single_instance_tests)
if(DBUS_RUN_SESSION)
  set(chitra_single_instance_command "${DBUS_RUN_SESSION}" --config-file "${CMAKE_SOURCE_DIR}/tests/session-bus.conf"
      -- $<TARGET_FILE:chitra_single_instance_tests>)
endif()
chitra_test_class("${CMAKE_SOURCE_DIR}/tests/single_instance_tests.cpp" class parts)
chitra_add_class_tests(chitra_single_instance_tests chitra_single_instance_tests ${class} ${parts}
                       ${chitra_single_instance_command})
if(DBUS_RUN_SESSION)
  foreach(part RANGE 1 ${parts})
    set_property(TEST chitra_single_instance_tests_${part} APPEND PROPERTY ENVIRONMENT CHITRA_TEST_PRIVATE_BUS=1)
  endforeach()
endif()

# Bench harness (F0.1): the synthetic-library generator, the callgrind hot paths and tests. Not installed.
add_library(chitra_bench_fixture_lib STATIC bench/fixture.cpp bench/fixture.h)
target_include_directories(chitra_bench_fixture_lib PUBLIC bench)
target_link_libraries(chitra_bench_fixture_lib PUBLIC chitra_core)
add_executable(chitra_bench_fixture bench/fixture_main.cpp)
target_link_libraries(chitra_bench_fixture PRIVATE chitra_bench_fixture_lib)
# Hot paths run under callgrind by bin/bench --part static (valgrind's header is optional).
add_executable(chitra_bench_hotpaths bench/hotpaths_main.cpp)
target_link_libraries(chitra_bench_hotpaths PRIVATE chitra_core)
add_executable(chitra_bench_tests bench/tests/bench_tests.cpp)
target_link_libraries(chitra_bench_tests PRIVATE chitra_bench_fixture_lib Qt6::Test)
chitra_cheap_compile(chitra_bench_tests)
chitra_qt_test(chitra_bench_tests)
set_tests_properties(chitra_bench_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

# scripts/qa.py passes the sidecar venv it uses (bin/qa --container keeps its own).
if(NOT CHITRA_SYNC_PYTHON)
  if(EXISTS "${CMAKE_SOURCE_DIR}/sync/.venv/bin/python")
    set(CHITRA_SYNC_PYTHON "${CMAKE_SOURCE_DIR}/sync/.venv/bin/python")
  else()
    set(CHITRA_SYNC_PYTHON "python3")
  endif()
endif()
# In parts that run side by side, so that none nears the caller's hang guard (docs/qa.md). The tests
# that run real servers take the longest, and are in three of them: test_after_close.py in the first,
# test_shared_server.py in the second, test_sync_for_guests.py in the third. A part that grows past
# about a minute on a quiet machine is to be divided again: CI takes two to three times as long.
foreach(part IN ITEMS
    "1:test_a[a-f]*.py" "2:test_s[!y]*.py" "3:test_sy*.py"
    "4:test_[b-e]*.py" "5:test_[!a-ms]*.py" "6:test_a[!a-f]*.py" "7:test_[f-m]*.py")
  string(REGEX REPLACE "^([0-9]):(.*)$" "\\1;\\2" part "${part}")
  list(GET part 0 number)
  list(GET part 1 files)
  add_test(
    NAME chitra_sync_tests_${number}
    COMMAND "${CHITRA_SYNC_PYTHON}" -m unittest discover -s "${CMAKE_SOURCE_DIR}/sync/tests" -p "${files}" -v
  )
endforeach()
set_tests_properties(
  chitra_sync_tests_1 chitra_sync_tests_2 chitra_sync_tests_3 chitra_sync_tests_4
  chitra_sync_tests_5 chitra_sync_tests_6 chitra_sync_tests_7 PROPERTIES
  ENVIRONMENT "PYTHONPATH=${CMAKE_SOURCE_DIR}/sync/src"
  LABELS "pure-python")
add_test(
  NAME chitra_bench_compare_tests
  COMMAND "${CHITRA_SYNC_PYTHON}" -m unittest discover -s "${CMAKE_SOURCE_DIR}/bench/tests" -p "test_*.py" -v
)
set_tests_properties(chitra_bench_compare_tests PROPERTIES LABELS "pure-python")

add_test(NAME chitra_qa_runner_tests
  COMMAND "${CHITRA_SYNC_PYTHON}" -m unittest discover -s "${CMAKE_SOURCE_DIR}/tests" -p "test_qa*.py" -v)
set_tests_properties(chitra_qa_runner_tests PROPERTIES LABELS "pure-python")

# `chitra --demo` as a user runs it: real binary, real folders pointed at temporary ones.
# Under its own session bus, like the single-instance tests, when there is one.
if(DBUS_RUN_SESSION)
  set(chitra_demo_bus "${DBUS_RUN_SESSION}" -- env CHITRA_TEST_PRIVATE_BUS=1)
endif()
add_test(NAME chitra_demo_tests
  COMMAND ${chitra_demo_bus} "${CHITRA_SYNC_PYTHON}" -m unittest discover -s "${CMAKE_SOURCE_DIR}/tests" -p "test_demo.py" -v)
set_tests_properties(chitra_demo_tests PROPERTIES ENVIRONMENT "CHITRA_BINARY=$<TARGET_FILE:chitra>")

# What the built binary writes to stderr while it plays a video.
add_test(NAME chitra_video_output_tests
  COMMAND "${CHITRA_SYNC_PYTHON}" -m unittest discover -s "${CMAKE_SOURCE_DIR}/tests" -p "test_video_quiet.py" -v)
set_tests_properties(chitra_video_output_tests PROPERTIES ENVIRONMENT "CHITRA_BINARY=$<TARGET_FILE:chitra>")

# The image index worker with a stand-in model; tests/test_index_model.py needs the real one.
add_test(NAME chitra_index_tests
  COMMAND "${CHITRA_SYNC_PYTHON}" -m unittest discover -s "${CMAKE_SOURCE_DIR}/tests" -p "test_index.py" -v)
set_tests_properties(chitra_index_tests PROPERTIES LABELS "pure-python")
add_test(NAME chitra_index_faces_tests
  COMMAND "${CHITRA_SYNC_PYTHON}" -m unittest discover -s "${CMAKE_SOURCE_DIR}/tests" -p "test_index_faces.py" -v)
set_tests_properties(chitra_index_faces_tests PROPERTIES LABELS "pure-python")
add_test(NAME chitra_index_reader_tests
  COMMAND "${CHITRA_SYNC_PYTHON}" -m unittest discover -s "${CMAKE_SOURCE_DIR}/tests" -p "test_index_reader.py" -v)
set_tests_properties(chitra_index_reader_tests PROPERTIES LABELS "pure-python")
# Builds of some photos against builds of all, on seeded random libraries (#822).
add_test(NAME chitra_index_batches_tests
  COMMAND "${CHITRA_SYNC_PYTHON}" -m unittest discover -s "${CMAKE_SOURCE_DIR}/tests" -p "test_index_batches.py" -v)
set_tests_properties(chitra_index_batches_tests PROPERTIES LABELS "pure-python")
# Naming the faces (#679) and scoring covers (#843) need numpy, which the worker gets from its script header and the
# sidecar's Python lacks. Their tests run with a Python that has it already, prepared beforehand, as the tests never
# install anything: CI's system Python (python-numpy in ci/packages.txt), or -DCHITRA_NAMING_PYTHON=<a python>. Without
# one they are skipped, said here and in ctest's summary; with CHITRA_REQUIRE_NAMING_TESTS (the QA runner in CI's
# container) that is an error.
set(CHITRA_NAMING_PYTHON "" CACHE FILEPATH "A Python with numpy, for the face naming tests")
option(CHITRA_REQUIRE_NAMING_TESTS "Refuse to configure without a Python with numpy for the face naming tests" OFF)
set(chitra_naming_python "")
foreach(candidate IN ITEMS "${CHITRA_NAMING_PYTHON}" "${Python3_EXECUTABLE}" "${CHITRA_SYNC_PYTHON}")
  if(candidate AND NOT chitra_naming_python)
    execute_process(COMMAND "${candidate}" -c "import numpy" RESULT_VARIABLE chitra_no_numpy OUTPUT_QUIET ERROR_QUIET)
    if(chitra_no_numpy EQUAL 0)
      set(chitra_naming_python "${candidate}")
    endif()
  endif()
endforeach()
# One file only: these differ in each worktree, and on every command line they kept ccache from
# sharing the test files between them.
set_source_files_properties(tests/source_dir.cpp PROPERTIES COMPILE_DEFINITIONS
  "CHITRA_SOURCE_DIR=\"${CMAKE_SOURCE_DIR}\";CHITRA_SYNC_PYTHON=\"${CHITRA_SYNC_PYTHON}\";CHITRA_NAMING_PYTHON=\"${chitra_naming_python}\"")
if(chitra_naming_python)
  add_test(NAME chitra_index_names_tests
    COMMAND "${chitra_naming_python}" -m unittest discover -s "${CMAKE_SOURCE_DIR}/tests" -p "test_index_names.py" -v)
  set_tests_properties(chitra_index_names_tests PROPERTIES ENVIRONMENT "CHITRA_BINARY=$<TARGET_FILE:chitra>")
  add_test(NAME chitra_index_covers_tests
    COMMAND "${chitra_naming_python}" -m unittest discover -s "${CMAKE_SOURCE_DIR}/tests" -p "test_index_covers.py" -v)
elseif(CHITRA_REQUIRE_NAMING_TESTS)
  message(FATAL_ERROR "No Python with numpy for chitra_index_names_tests and chitra_index_covers_tests: install python-numpy, or pass -DCHITRA_NAMING_PYTHON")
else()
  set(chitra_skip_naming "No Python with numpy: the face naming and cover score tests are skipped (pass -DCHITRA_NAMING_PYTHON=<a python with numpy>)")
  message(STATUS "${chitra_skip_naming}")
  add_test(NAME chitra_index_names_tests COMMAND "${CMAKE_COMMAND}" -E echo "${chitra_skip_naming}")
  set_tests_properties(chitra_index_names_tests PROPERTIES SKIP_REGULAR_EXPRESSION "cover score tests are skipped")
  add_test(NAME chitra_index_covers_tests COMMAND "${CMAKE_COMMAND}" -E echo "${chitra_skip_naming}")
  set_tests_properties(chitra_index_covers_tests PROPERTIES SKIP_REGULAR_EXPRESSION "cover score tests are skipped")
endif()
# The commands that drive it, in the built binary.
add_test(NAME chitra_cli_index_tests
  COMMAND "${CHITRA_SYNC_PYTHON}" -m unittest discover -s "${CMAKE_SOURCE_DIR}/tests" -p "test_cli_index.py" -v)
set_tests_properties(chitra_cli_index_tests PROPERTIES ENVIRONMENT "CHITRA_BINARY=$<TARGET_FILE:chitra>")
# `chitra sync` and the sync a read starts, with a real chitra-sync and the fake iCloud of its tests.
add_test(NAME chitra_cli_sync_tests
  COMMAND "${CHITRA_SYNC_PYTHON}" -m unittest discover -s "${CMAKE_SOURCE_DIR}/tests" -p "test_cli_sync.py" -v)
set_tests_properties(chitra_cli_sync_tests PROPERTIES
  ENVIRONMENT "CHITRA_BINARY=$<TARGET_FILE:chitra>;PYTHONPATH=${CMAKE_SOURCE_DIR}/sync/src")

add_test(NAME chitra_installer_tests
  COMMAND "${CHITRA_SYNC_PYTHON}" "${CMAKE_SOURCE_DIR}/tests/test_install.py" -v)
set_tests_properties(chitra_installer_tests PROPERTIES LABELS "pure-python")

# bin/land against a fake `gh`.
add_test(NAME chitra_land_tests
  COMMAND "${CHITRA_SYNC_PYTHON}" "${CMAKE_SOURCE_DIR}/tests/test_land.py" -v)
set_tests_properties(chitra_land_tests PROPERTIES LABELS "pure-python")

# Migration runner tests, including checks that C++ and chitra-sync agree.
add_executable(chitra_migration_tests tests/migration_tests.cpp tests/source_dir.cpp tests/source_dir.h)
target_link_libraries(chitra_migration_tests PRIVATE chitra_core Qt6::Test)
chitra_cheap_compile(chitra_migration_tests)
chitra_qt_test(chitra_migration_tests)
endif()

# `cmake --install build --prefix ~/.local` puts the app in the launcher
# before it is packaged; a package installs the same files under /usr.
include(GNUInstallDirs)
install(TARGETS chitra RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES share/chitra.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES share/chitra.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
install(FILES LICENSE THIRD_PARTY_NOTICES.md DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/chitra)
install(FILES LICENSES/LGPL-3.0-only.txt LICENSES/GPL-3.0-only.txt
  DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/chitra)
install(DIRECTORY "${CHITRA_DEMO_DIR}/" DESTINATION ${CMAKE_INSTALL_DATADIR}/chitra/demo)
install(PROGRAMS share/index/chitra_index.py DESTINATION ${CMAKE_INSTALL_DATADIR}/chitra/index)
install(FILES share/index/chitra_reader.py DESTINATION ${CMAKE_INSTALL_DATADIR}/chitra/index)
