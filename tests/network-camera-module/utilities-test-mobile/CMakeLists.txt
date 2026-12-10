BuildQTExecutable(network-camera-module-utilities-test
        ${CMAKE_CURRENT_SOURCE_DIR}
        NetworkCameraModuleUtilitiesTest
        network-component-pc
        system-component-pc
        p2p-network-component-pc
        network-camera-module
        virtual-camera
        Qt6::Quick
)

LinkVirtualCameraLibs(network-camera-module-utilities-test)
if (NOT ANDROID)
    target_link_libraries(network-camera-module-utilities-test PRIVATE Qt6::Multimedia)
    LinkFFMPEGLibs(network-camera-module-utilities-test)
endif()