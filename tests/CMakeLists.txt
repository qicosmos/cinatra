set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/tests)
set(project_name test_cinatra)
add_definitions(-DINJECT_FOR_HTTP_CLIENT_TEST)
add_definitions(-DINJECT_FOR_HTTP_SEVER_TEST)
add_executable(${project_name}
		test_coro_http_server.cpp
        test_cinatra.cpp
        test_cinatra_websocket.cpp
        test_cmdline.cpp
        main.cpp
        )
target_compile_definitions(${project_name} PRIVATE ASYNC_SIMPLE_HAS_NOT_AIO INJECT_FOR_HTTP_CLIENT_TEST)
target_include_directories(${project_name} PRIVATE
        ${cinatra_SOURCE_DIR}/include
		${cinatra_SOURCE_DIR}/include/cinatra
)
if(ENABLE_METRIC_JSON)
	target_include_directories(${project_name} PRIVATE
	${cinatra_SOURCE_DIR}/iguana
	)
endif()

find_package(ZLIB)
if (ZLIB_FOUND)
    add_definitions(-DCINATRA_ENABLE_GZIP)
endif ()

option(SKIP_TIME_TEST "skip time tests" OFF)
if(SKIP_TIME_TEST) 
	message(STATUS "skip time tests")
    add_definitions(-DSKIP_TIME_TEST)
endif()

add_test(NAME ${project_name} COMMAND test_cinatra)

if(BUILD_HTTPARENA)
    add_executable(test_httparena_json test_httparena_json.cpp main.cpp)
    target_include_directories(test_httparena_json PRIVATE
        ${cinatra_SOURCE_DIR}/iguana ${cinatra_SOURCE_DIR}/benchmark/httparena)
    add_test(NAME test_httparena_json COMMAND test_httparena_json)
endif()

add_executable(test_http_pipeline test_http_pipeline.cpp main.cpp)
target_compile_definitions(test_http_pipeline PRIVATE ASYNC_SIMPLE_HAS_NOT_AIO)
if (ENABLE_SSL)
    target_link_libraries(test_http_pipeline PRIVATE OpenSSL::SSL OpenSSL::Crypto)
endif ()
if (ZLIB_FOUND)
    target_link_libraries(test_http_pipeline PRIVATE ${ZLIB_LIBRARIES})
endif ()
add_test(NAME test_http_pipeline COMMAND test_http_pipeline)
set_tests_properties(test_http_pipeline PROPERTIES TIMEOUT 30)

add_executable(test_static_precompressed test_static_precompressed.cpp main.cpp)
target_compile_definitions(test_static_precompressed PRIVATE ASYNC_SIMPLE_HAS_NOT_AIO)
if (ENABLE_SSL)
    target_link_libraries(test_static_precompressed PRIVATE OpenSSL::SSL OpenSSL::Crypto)
endif ()
if (ZLIB_FOUND)
    target_link_libraries(test_static_precompressed PRIVATE ${ZLIB_LIBRARIES})
endif ()
add_test(NAME test_static_precompressed COMMAND test_static_precompressed)
set_tests_properties(test_static_precompressed PROPERTIES TIMEOUT 30)

add_executable(test_tls_context test_tls_context.cpp main.cpp)
target_compile_definitions(test_tls_context PRIVATE ASYNC_SIMPLE_HAS_NOT_AIO)
if (ENABLE_SSL)
    target_link_libraries(test_tls_context PRIVATE OpenSSL::SSL OpenSSL::Crypto)
endif ()
if (ZLIB_FOUND)
    target_link_libraries(test_tls_context PRIVATE ${ZLIB_LIBRARIES})
endif ()
add_test(NAME test_tls_context COMMAND test_tls_context)
set_tests_properties(test_tls_context PROPERTIES TIMEOUT 30)

if(ENABLE_SSL)
    add_executable(test_tls_header_body test_tls_header_body.cpp main.cpp)
    target_compile_definitions(test_tls_header_body PRIVATE ASYNC_SIMPLE_HAS_NOT_AIO)
    target_link_libraries(test_tls_header_body PRIVATE OpenSSL::SSL OpenSSL::Crypto)
    if(ZLIB_FOUND)
        target_link_libraries(test_tls_header_body PRIVATE ${ZLIB_LIBRARIES})
    endif()
    add_test(NAME test_tls_header_body COMMAND test_tls_header_body)
    set_tests_properties(test_tls_header_body PROPERTIES TIMEOUT 30)
endif()

add_executable(test_websocket_buffering test_websocket_buffering.cpp main.cpp)
target_compile_definitions(test_websocket_buffering PRIVATE ASYNC_SIMPLE_HAS_NOT_AIO)
if (ENABLE_SSL)
    target_link_libraries(test_websocket_buffering PRIVATE OpenSSL::SSL OpenSSL::Crypto)
endif ()
if (ZLIB_FOUND)
    target_link_libraries(test_websocket_buffering PRIVATE ${ZLIB_LIBRARIES})
endif ()
add_test(NAME test_websocket_buffering COMMAND test_websocket_buffering)
set_tests_properties(test_websocket_buffering PROPERTIES TIMEOUT 30)

add_executable(test_gzip_stream test_gzip_stream.cpp main.cpp)
target_compile_definitions(test_gzip_stream PRIVATE ASYNC_SIMPLE_HAS_NOT_AIO)
if (ENABLE_SSL)
    target_link_libraries(test_gzip_stream PRIVATE OpenSSL::SSL OpenSSL::Crypto)
endif ()
if (ZLIB_FOUND)
    target_link_libraries(test_gzip_stream PRIVATE ${ZLIB_LIBRARIES})
endif ()
if(TARGET httparena_isal AND CINATRA_ENABLE_LIBDEFLATE)
    target_link_libraries(test_gzip_stream PRIVATE httparena_isal)
endif()
add_test(NAME test_gzip_stream COMMAND test_gzip_stream)
set_tests_properties(test_gzip_stream PROPERTIES TIMEOUT 30)

if (ZLIB_FOUND)
	target_link_libraries(${project_name} ${ZLIB_LIBRARIES})
endif()

if (ENABLE_BROTLI)
	include_directories(${BROTLI_INCLUDE_DIRS})
	target_link_libraries(${project_name} ${BROTLI_LIBRARIES})
endif()

# test_coro_file
option(ENABLE_FILE_IO_URING "enable io_uring" OFF)
if(ENABLE_FILE_IO_URING)
    message(STATUS "enable io_uring")
    add_definitions(-DENABLE_FILE_IO_URING)
    add_definitions(-DASIO_HAS_FILE)
    add_definitions(-DASIO_HAS_IO_URING)
endif()

if(WIN32)
    message(STATUS "windows has file")
	add_definitions(-DASIO_HAS_FILE)
	add_definitions(-DASIO_HAS_IOCP)
endif()

option(USE_PREAD_WRITE "enable pread and pwrite" OFF)
if(USE_PREAD_WRITE)
	message(STATUS "use pread and pwrite")
    add_definitions(-DUSE_PREAD_WRITE)
endif()

if (UNIX)
SET(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -g -pthread")
endif()

## manual import
include_directories(${cinatra_SOURCE_DIR}/include)
include_directories(${cinatra_SOURCE_DIR}/iguana)

add_executable(test_corofile
        test_corofile.cpp
        )

if(ENABLE_FILE_IO_URING)
  if (UNIX)
	if (ENABLE_SSL)
		target_link_libraries(test_corofile PRIVATE uring OpenSSL::SSL OpenSSL::Crypto)
	else()
		target_link_libraries(test_corofile PRIVATE uring)
	endif()
  endif()
else()
  if (ENABLE_SSL)
	target_link_libraries(test_corofile PRIVATE OpenSSL::SSL OpenSSL::Crypto)
  endif()
endif()

add_test(NAME test_corofile COMMAND test_corofile)

add_executable(test_time_util
        test_time_util.cpp
        )
target_link_libraries(test_time_util PRIVATE Threads::Threads)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(test_time_util PRIVATE "-Wl,--wrap=gmtime" "-Wl,--wrap=gmtime_r")
endif()
add_test(NAME test_time_util COMMAND test_time_util)

add_executable(test_rlimiter test_token_bucket_rlimiter.cpp)

if (ENABLE_SSL)
    target_link_libraries(test_rlimiter PRIVATE OpenSSL::SSL OpenSSL::Crypto)
endif ()

add_test(NAME test_rlimiter COMMAND test_rlimiter)

add_executable(test_metric
        test_metric.cpp
        )

if (ENABLE_SSL)
    find_package(OpenSSL REQUIRED)
    add_definitions(-DCINATRA_ENABLE_SSL)
    target_link_libraries(test_cinatra  OpenSSL::SSL OpenSSL::Crypto)
	target_link_libraries(test_metric  OpenSSL::SSL OpenSSL::Crypto)
endif ()

add_executable(test_http_parse
        test_http_parse.cpp
        )
if (UNIX)
	if (ENABLE_SSL)
		target_link_libraries(test_http_parse ${ZLIB_LIBRARIES} OpenSSL::SSL OpenSSL::Crypto)
	else()
		target_link_libraries(test_http_parse ${ZLIB_LIBRARIES})
	endif()
endif()

if (ENABLE_SIMD STREQUAL "AARCH64")
	if (CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "aarch64")
		add_library(neon INTERFACE IMPORTED)
		target_compile_options(neon INTERFACE -march=armv8-a+fp+simd)
		target_link_libraries(test_http_parse neon)
	endif ()
elseif (ENABLE_SIMD STREQUAL "SSE42")
	if (CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "x86_64")
		add_library(sse4_2 INTERFACE IMPORTED)
		if(MSVC)
			target_compile_options(sse4_2 INTERFACE /arch:SSE4.2)
		else()
			target_compile_options(sse4_2 INTERFACE -msse4.2)
		endif()
		target_link_libraries(test_http_parse sse4_2)
	endif ()
elseif (ENABLE_SIMD STREQUAL "AVX2")
	if (CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "x86_64")
		add_library(avx2 INTERFACE IMPORTED)
		if(MSVC)
			target_compile_options(avx2 INTERFACE /arch:AVX2)
		else()
			target_compile_options(avx2 INTERFACE -mavx2)
		endif()
		target_link_libraries(test_http_parse avx2)
		set(CMAKE_CXX_FLAGS "-fpermissive")
	endif ()
endif ()

add_test(NAME test_http_parse COMMAND test_http_parse)
