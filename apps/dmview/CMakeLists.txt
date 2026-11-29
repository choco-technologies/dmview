# ======================================================================
#               dmview - the display service
# ======================================================================
# One instance per display, started by the device rule in
# configs/dmview.rules from configs/dmview@.ini.
set(DMOD_MODULE_NAME        dmview)
set(DMOD_AUTHOR_NAME        "Patryk Kubiak")
# (a rent opens a view and draws a second one, 4096 was not enough on the ESP32-S3)
set(DMOD_STACK_SIZE         6144)
set(DMOD_PRIORITY           1)
set(DMOD_DMR_PATH           ${CMAKE_CURRENT_SOURCE_DIR}/dmview.dmr)
set(DMOD_MAL_IMPLS          )
# The keyboard of symbols (views/symbols.html) becomes a view with its font: dmod converts it at build time and packages it as the module's views
# (/eviews/dmview/symbols.dmv on the device).
set(DMOD_ASSETS_PATHS       ${CMAKE_CURRENT_SOURCE_DIR}/views)
# (the views of every module of this project that has some are converted into one directory by default: this one's are its own)
set(DMOD_VIEWS_DIR          ${CMAKE_BINARY_DIR}/views-dmview)

dmod_add_executable(${DMOD_MODULE_NAME} ${DMOD_MODULE_VERSION}
    src/main.c
)

# dmdrvi:     the display and device file system ioctls (headers).
# libinput:   the events of every input (read by the inputd services).
# dmosi:      tick count, the stop semaphore.
# dmvfs:      (+ dmfsi, its headers) flush of the display after drawing (the driver cleans the data cache).
# libsystemd: graceful stop.
dmod_link_modules(${DMOD_MODULE_NAME}
    dmdrvi@>=2.5
    dmfsi
    dmosi
    dmvfs
    libinput
    libsystemd
)

target_link_libraries(${DMOD_MODULE_NAME}
    libdmview_if
)

# dmdma: long runs of image lines (a wallpaper) copied by the DMA - a package of a CPU family, so not on the host
if(DMOD_CPU_FAMILY)
    dmod_link_modules(${DMOD_MODULE_NAME}
        dmdma
    )
    target_compile_definitions(${DMOD_MODULE_NAME} PRIVATE DMVIEW_DMA=1)
endif()
