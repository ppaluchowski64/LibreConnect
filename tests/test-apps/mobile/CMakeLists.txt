BuildQTExecutable(appLibreConnect_test_mobile
        ${CMAKE_CURRENT_SOURCE_DIR}
        LibreConnect.mobile
        network-component-pc
        system-component-pc
        p2p-network-component-pc
        Qt6::Core
        Qt6::Gui
        Qt6::Quick
        Qt6::Qml
        modules-manager
)

LinkVirtualCameraLibs(appLibreConnect_test_mobile)
if (NOT ANDROID)
    target_link_libraries(appLibreConnect_test_mobile PRIVATE Qt6::Multimedia)
    LinkFFMPEGLibs(appLibreConnect_test_mobile)
endif()