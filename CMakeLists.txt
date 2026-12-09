cmake_minimum_required(VERSION 3.5.0)
project(OS LANGUAGES C ASM)



set(OS_TARGET_PLATFORM "x86_64")

file(GLOB_RECURSE SOURCES "src/kernel/*.h" "src/kernel/*.c" )
file(GLOB_RECURSE ALL_ASM_SOURCES "src/*.asm")

option(HERMES_PROFILER "Build the sampling profiler" OFF)
set(HERMES_PROFILER_BUFFER_MIB 48 CACHE STRING "Profiler sample buffer per CPU, in MiB")
if(HERMES_PROFILER)
    file(GLOB PROFILER_C_SOURCES "profiler/kernel/*.c")
    file(GLOB PROFILER_ASM_SOURCES "profiler/kernel/*.asm")
    list(APPEND SOURCES ${PROFILER_C_SOURCES})
    list(APPEND ALL_ASM_SOURCES ${PROFILER_ASM_SOURCES})
endif()

option(HERMES_UNIKERNEL "Trusted workload: every process runs in ring 0, syscalls are direct calls" OFF)
set(HERMES_NETISR_IDLE_POLL_US 30 CACHE STRING "How long an idle CPU keeps polling RX after the last packet, in µs (0 disables)")
set(HERMES_NETISR_IDLE_POLL_MAX_US 100 CACHE STRING "Upper bound on one idle RX poll, in µs")

function(hermes_choice name default doc)
    set(${name} ${default} CACHE STRING "${doc}")
    set_property(CACHE ${name} PROPERTY STRINGS ${ARGN})
    if(NOT ${name} IN_LIST ARGN)
        message(FATAL_ERROR "${name}=${${name}} is not one of: ${ARGN}")
    endif()
endfunction()

hermes_choice(HERMES_PAGE_SIZE 2M "Kernel direct map granule, and transparent 2 MiB pages for anonymous user memory" 2M 4K)
hermes_choice(HERMES_SCHED_POLICY global "One shared FIFO run queue, or per-CPU run queues with affinity and stealing" global percpu)
set(HERMES_SCHED_HZ 1000 CACHE STRING "Scheduler tick rate")
hermes_choice(HERMES_NETISR_MODE softintr "Where network RX work runs: softints, per-CPU kernel threads, or a dedicated polling CPU" softintr thread poll)
option(HERMES_NET_OFFLOAD "Negotiate checksum offload and TSO with the NIC" ON)
option(HERMES_NET_TX_BATCH "Batch TX doorbells per CPU and per device" ON)
set(HERMES_NETISR_FLOWS 8 CACHE STRING "Software flow queues per mpsafe protocol")
hermes_choice(HERMES_NET_LOCKING fine "TCP under per-socket locks, or everything under the global net lock" fine giant)
hermes_choice(HERMES_VFS_MODEL direct "Socket syscalls straight from the fd to the socket layer, or through the generic VFS file path" direct generic)
option(HERMES_KSTAT "Per-CPU counters and PMU events at /dev/kstat" OFF)

# Network-stack ablation switches: each default is the stack as it always was.
option(HERMES_TCP_SACK "Offer and accept SACK-permitted (OFF: NewReno partial-ACK recovery only)" ON)
option(HERMES_TCP_TIMESTAMPS "Offer and accept RFC 7323 timestamps (OFF: RTT from one timed segment per window)" ON)
option(HERMES_TCP_WSCALE "Offer and accept RFC 7323 window scaling" ON)
hermes_choice(HERMES_TCP_INIT_CWND rfc3390 "TCP initial congestion window: RFC 3390 (2-4 segments) or 10 segments" rfc3390 10)
set(HERMES_TCP_RTO_MIN_MS 1000 CACHE STRING "Lower bound on the TCP retransmission timeout, in ms")
option(HERMES_TCP_DELACK "Delayed ACKs (OFF: ACK every data segment immediately)" ON)
option(HERMES_TCP_IDLE_RESTART "Reset cwnd to the initial window after an idle RTO" ON)
hermes_choice(HERMES_TCP_BUF default "Default TCP socket buffers: 256 KiB send / 64 KiB receive, or 1 MiB both" default large)
set(HERMES_TCP_DUPACK_THRESH 3 CACHE STRING "Duplicate ACKs that trigger fast retransmit")
option(HERMES_VIRTIO_EVENT_IDX "Negotiate VIRTIO_RING_F_EVENT_IDX with virtio-net (OFF: flags-based notification suppression)" ON)
option(HERMES_VIRTIO_MRG_RXBUF "Negotiate VIRTIO_NET_F_MRG_RXBUF (OFF: one 2 KiB buffer per frame, no guest TSO)" ON)
option(HERMES_VIRTIO_INDIRECT "Negotiate VIRTIO_RING_F_INDIRECT_DESC for virtio-net TX" ON)
option(HERMES_NETBUF_CACHE "Per-CPU netbuf magazines and global depot (OFF: every netbuf through malloc/free)" ON)
hermes_choice(HERMES_NETISR_BUDGET default "netisr budgets: RX 128 / drain 256 / per queue 64, or each divided by 8" default small)
set(HERMES_INPCB_HASH 128 CACHE STRING "Buckets in the inpcb connection and port hashes")
option(HERMES_NETISR_IDLE_KICK "A busy CPU hands pending netisr work to an idle CPU" ON)
hermes_choice(HERMES_IRQ_ROUTING spread "IOAPIC and MSI-X destinations: spread over CPUs 1..n-1, or all on CPU 0" spread cpu0)
foreach(_num HERMES_TCP_RTO_MIN_MS HERMES_TCP_DUPACK_THRESH HERMES_INPCB_HASH)
    if(NOT ${_num} MATCHES "^[1-9][0-9]*$")
        message(FATAL_ERROR "${_num}=${${_num}} must be a positive integer")
    endif()
endforeach()

set(HERMES_CONFIG_STRING "page=${HERMES_PAGE_SIZE},sched=${HERMES_SCHED_POLICY},hz=${HERMES_SCHED_HZ},netisr=${HERMES_NETISR_MODE},offload=${HERMES_NET_OFFLOAD},txbatch=${HERMES_NET_TX_BATCH},flows=${HERMES_NETISR_FLOWS},locking=${HERMES_NET_LOCKING},vfs=${HERMES_VFS_MODEL},unikernel=${HERMES_UNIKERNEL},idlepoll=${HERMES_NETISR_IDLE_POLL_US},sack=${HERMES_TCP_SACK},ts=${HERMES_TCP_TIMESTAMPS},wscale=${HERMES_TCP_WSCALE},iw=${HERMES_TCP_INIT_CWND},rtomin=${HERMES_TCP_RTO_MIN_MS},delack=${HERMES_TCP_DELACK},idlerestart=${HERMES_TCP_IDLE_RESTART},tcpbuf=${HERMES_TCP_BUF},dupthresh=${HERMES_TCP_DUPACK_THRESH},evidx=${HERMES_VIRTIO_EVENT_IDX},mrgrxbuf=${HERMES_VIRTIO_MRG_RXBUF},indirect=${HERMES_VIRTIO_INDIRECT},nbcache=${HERMES_NETBUF_CACHE},budget=${HERMES_NETISR_BUDGET},inpcbhash=${HERMES_INPCB_HASH},idlekick=${HERMES_NETISR_IDLE_KICK},irq=${HERMES_IRQ_ROUTING}")
set(HERMES_MODE_DEFINITIONS
    HERMES_CONFIG_STRING="${HERMES_CONFIG_STRING}"
    HERMES_SCHED_HZ=${HERMES_SCHED_HZ}
    NETISR_FLOWS=${HERMES_NETISR_FLOWS}
    TCP_RTO_MIN_MS=${HERMES_TCP_RTO_MIN_MS}
    TCP_DUPACK_THRESH=${HERMES_TCP_DUPACK_THRESH}
    INPCB_HASH_SIZE=${HERMES_INPCB_HASH})
if(HERMES_PAGE_SIZE STREQUAL 4K)
    list(APPEND HERMES_MODE_DEFINITIONS HERMES_PAGE_SIZE_4K)
endif()
if(HERMES_SCHED_POLICY STREQUAL percpu)
    list(APPEND HERMES_MODE_DEFINITIONS HERMES_SCHED_PERCPU)
endif()
if(HERMES_NETISR_MODE STREQUAL thread)
    list(APPEND HERMES_MODE_DEFINITIONS HERMES_NETISR_THREAD)
elseif(HERMES_NETISR_MODE STREQUAL poll)
    list(APPEND HERMES_MODE_DEFINITIONS HERMES_NETISR_POLL)
endif()
if(NOT HERMES_NET_OFFLOAD)
    list(APPEND HERMES_MODE_DEFINITIONS HERMES_NET_NO_OFFLOAD)
endif()
if(NOT HERMES_NET_TX_BATCH)
    list(APPEND HERMES_MODE_DEFINITIONS HERMES_NET_NO_TX_BATCH)
endif()
if(HERMES_NET_LOCKING STREQUAL giant)
    list(APPEND HERMES_MODE_DEFINITIONS HERMES_NET_GIANT)
endif()
if(HERMES_VFS_MODEL STREQUAL generic)
    list(APPEND HERMES_MODE_DEFINITIONS HERMES_VFS_GENERIC)
endif()
if(HERMES_KSTAT)
    list(APPEND HERMES_MODE_DEFINITIONS HERMES_KSTAT)
endif()
foreach(_flag SACK TIMESTAMPS WSCALE DELACK IDLE_RESTART)
    if(NOT HERMES_TCP_${_flag})
        list(APPEND HERMES_MODE_DEFINITIONS HERMES_TCP_NO_${_flag})
    endif()
endforeach()
if(HERMES_TCP_INIT_CWND STREQUAL 10)
    list(APPEND HERMES_MODE_DEFINITIONS HERMES_TCP_IW10)
endif()
if(HERMES_TCP_BUF STREQUAL large)
    list(APPEND HERMES_MODE_DEFINITIONS HERMES_TCP_BUF_LARGE)
endif()
foreach(_flag EVENT_IDX MRG_RXBUF INDIRECT)
    if(NOT HERMES_VIRTIO_${_flag})
        list(APPEND HERMES_MODE_DEFINITIONS HERMES_VIRTIO_NO_${_flag})
    endif()
endforeach()
if(NOT HERMES_NETBUF_CACHE)
    list(APPEND HERMES_MODE_DEFINITIONS HERMES_NETBUF_NO_CACHE)
endif()
if(HERMES_NETISR_BUDGET STREQUAL small)
    list(APPEND HERMES_MODE_DEFINITIONS HERMES_NETISR_BUDGET_SMALL)
endif()
if(NOT HERMES_NETISR_IDLE_KICK)
    list(APPEND HERMES_MODE_DEFINITIONS HERMES_NETISR_NO_IDLE_KICK)
endif()
if(HERMES_IRQ_ROUTING STREQUAL cpu0)
    list(APPEND HERMES_MODE_DEFINITIONS HERMES_IRQ_CPU0)
endif()
message(STATUS "Hermes configuration: ${HERMES_CONFIG_STRING}")

list(APPEND SOURCES ${ALL_ASM_SOURCES})
set_source_files_properties(${ALL_ASM_SOURCES} PROPERTIES LANGUAGE ASM)

get_filename_component(_asm_name "${CMAKE_ASM_COMPILER}" NAME_WE)
if(NOT _asm_name MATCHES "-as$" AND NOT _asm_name STREQUAL "as")
    set_source_files_properties(${ALL_ASM_SOURCES} PROPERTIES
        COMPILE_FLAGS "-x assembler")
endif()

string(FIND ${CMAKE_BINARY_DIR} "/" LAST_SLASH REVERSE)
string(SUBSTRING ${CMAKE_BINARY_DIR} ${LAST_SLASH} -1 CMAKE_BINARY_DIR_NAME)
string(REGEX REPLACE "^/" "" CMAKE_BINARY_DIR_NAME "${CMAKE_BINARY_DIR_NAME}")

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_custom_command(
        OUTPUT ${CMAKE_BINARY_DIR}/pci_ids.c
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/assets/compile_pci_ids.py
        ARGS ${CMAKE_SOURCE_DIR}/assets/pci.ids ${CMAKE_BINARY_DIR}/
        DEPENDS ${CMAKE_SOURCE_DIR}/assets/compile_pci_ids.py
        COMMENT "Generating pci_ids.c"
)

list(APPEND SOURCES ${CMAKE_BINARY_DIR}/pci_ids.c)

add_executable(${PROJECT_NAME}
        ${SOURCES}
        src/kernel/drivers/fs/vfs/vfs.c
        src/kernel/drivers/fs/vfs/vfs.h
        src/kernel/drivers/fs/vfs/driver.h
)
include_directories(src/kernel)
include_directories(include)

target_compile_options(${PROJECT_NAME} PRIVATE
    $<$<COMPILE_LANGUAGE:C>:-m64 -ffreestanding -fno-builtin -nostdinc
    -fno-pie -mno-red-zone -mno-sse>)
target_link_options(${PROJECT_NAME} PRIVATE
    -m64 -nostdlib -no-pie -static -z max-page-size=0x1000)

target_compile_definitions(${PROJECT_NAME} PRIVATE
    $<$<COMPILE_LANGUAGE:C>:NETISR_IDLE_POLL_US=${HERMES_NETISR_IDLE_POLL_US} NETISR_IDLE_POLL_MAX_US=${HERMES_NETISR_IDLE_POLL_MAX_US}>)
target_compile_definitions(${PROJECT_NAME} PRIVATE "$<$<COMPILE_LANGUAGE:C>:${HERMES_MODE_DEFINITIONS}>")

if(HERMES_PROFILER)
    target_include_directories(${PROJECT_NAME} PRIVATE profiler/kernel)
    target_compile_definitions(${PROJECT_NAME} PRIVATE
        $<$<COMPILE_LANGUAGE:C>:HERMES_PROFILER HERMES_PROFILER_BUFFER_MIB=${HERMES_PROFILER_BUFFER_MIB}>)
    target_compile_options(${PROJECT_NAME} PRIVATE
        $<$<COMPILE_LANGUAGE:C>:-fno-omit-frame-pointer -fno-optimize-sibling-calls -g>)
endif()

if(HERMES_UNIKERNEL)
    target_compile_definitions(${PROJECT_NAME} PRIVATE $<$<COMPILE_LANGUAGE:C>:HERMES_UNIKERNEL>)
    target_compile_options(${PROJECT_NAME} PRIVATE $<$<COMPILE_LANGUAGE:ASM>:--defsym=HERMES_UNIKERNEL=1>)
    set(HERMES_MLIBC_PREFIX ${CMAKE_SOURCE_DIR}/buildtools/cross-unikernel CACHE PATH "mlibc from UNIKERNEL=1 buildtools/mlibc-build.sh")
    if(NOT EXISTS ${HERMES_MLIBC_PREFIX}/usr/lib/libc.so)
        message(FATAL_ERROR "HERMES_UNIKERNEL needs a libc that calls kcall_entry: run UNIKERNEL=1 buildtools/mlibc-build.sh")
    endif()
else()
    set(HERMES_MLIBC_PREFIX ${CMAKE_SOURCE_DIR}/buildtools/cross)
endif()

set(MLIBC_LIB_DIR ${HERMES_MLIBC_PREFIX}/usr/lib)
set(MLIBC_SHARED_LIBS ld.so libc.so libdl.so libm.so libpthread.so libresolv.so librt.so libssp.so libutil.so)
list(TRANSFORM MLIBC_SHARED_LIBS PREPEND ${MLIBC_LIB_DIR}/)

foreach(_lib libgcc_s.so.1 libstdc++.so.6)
    set(_lib_path ${CMAKE_SOURCE_DIR}/buildtools/cross/x86_64-hermes/lib/${_lib})
    if(EXISTS ${_lib_path})
        list(APPEND MLIBC_SHARED_LIBS ${_lib_path})
    else()
        message(STATUS "${_lib} not found in the toolchain, leaving it off the image")
    endif()
endforeach()
set(MLIBC_IMAGE_LIBS ${MLIBC_SHARED_LIBS})
list(TRANSFORM MLIBC_IMAGE_LIBS REPLACE "^.*/" ${CMAKE_BINARY_DIR}/isodir/usr/lib/)

add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/isodir/boot/grub
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/assets/root_dir ${CMAKE_BINARY_DIR}/isodir/
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/isodir/usr/lib
        COMMAND ${CMAKE_COMMAND} -E copy ${MLIBC_SHARED_LIBS} ${CMAKE_BINARY_DIR}/isodir/usr/lib/
        COMMAND ${CMAKE_STRIP} --strip-unneeded ${MLIBC_IMAGE_LIBS}
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_BINARY_DIR}/${PROJECT_NAME} ${CMAKE_BINARY_DIR}/isodir/boot/${PROJECT_NAME}
        COMMENT "Generating your .iso file"
)

set(PROGRAMS_DIR ${CMAKE_SOURCE_DIR}/programs)
set(DASH_BINARY ${PROGRAMS_DIR}/usr/bin/dash)

add_custom_target(programs ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory ${PROGRAMS_DIR}
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${PROGRAMS_DIR} ${CMAKE_BINARY_DIR}/isodir/
        COMMENT "Copying programs/ into the isodir"
)
add_dependencies(${PROJECT_NAME} programs)

set(BUSYBOX_BINARY ${PROGRAMS_DIR}/usr/bin/busybox)
if(EXISTS ${BUSYBOX_BINARY})
    set(SHELL_BINARY ${BUSYBOX_BINARY})
elseif(EXISTS ${DASH_BINARY})
    set(SHELL_BINARY ${DASH_BINARY})
endif()

if(SHELL_BINARY)
    add_custom_command(TARGET programs POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/isodir/bin
            COMMAND ${CMAKE_COMMAND} -E copy ${SHELL_BINARY} ${CMAKE_BINARY_DIR}/isodir/shell
            COMMAND ${CMAKE_COMMAND} -E copy ${SHELL_BINARY} ${CMAKE_BINARY_DIR}/isodir/bin/sh
            COMMENT "Installing ${SHELL_BINARY} as /shell and /bin/sh"
    )
else()
    message(WARNING "no shell found, run tools/install-busybox.sh or tools/install-dash.sh and re-run cmake to get a /shell on the image")
endif()

add_subdirectory(src)
