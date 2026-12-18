cmake_minimum_required(VERSION 3.16)
project(gr-meosar VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_C_FLAGS_RELEASE "-O3")

option(NATIVE "Optimize for this CPU (-march=native)" ON)
if(NATIVE AND NOT APPLE)
	include(CheckCCompilerFlag)
	check_c_compiler_flag("-march=native" COMPILER_SUPPORTS_MARCH_NATIVE)
	if(COMPILER_SUPPORTS_MARCH_NATIVE)
		add_compile_options(-march=native)
	endif()
endif()

add_compile_options(-Wall -Wextra -Wno-unused-parameter)

find_package(Threads REQUIRED)

# Clean-room MIT C11 MEOSAR L-band decoder library (zero external DSP dependencies).
add_library(meosar_shared SHARED
	core/detect.c
	core/dsp.c
	core/engine.c
	core/fft.c
	core/fgb.c
	core/fgb_demod.c
	core/fgb_repeat.c
	core/mids.c
	core/sgb.c
	core/sgb_rx.c
)
set_target_properties(meosar_shared PROPERTIES
	OUTPUT_NAME meosar
	POSITION_INDEPENDENT_CODE ON
)
target_include_directories(meosar_shared PUBLIC core)
target_link_libraries(meosar_shared PRIVATE m Threads::Threads)

# MIT-licensed 406 MHz hex field decoder (third_party/dec406, Copyright Fabrice Morel).
file(GLOB DEC406_SRC third_party/dec406/src/*.c)
add_executable(dec406_hex ${DEC406_SRC})
target_include_directories(dec406_hex PRIVATE third_party/dec406/include)
target_compile_options(dec406_hex PRIVATE -w)
target_link_libraries(dec406_hex PRIVATE m)
