set(role ugv_root)
if(CONFIG_APP_ROLE_UGV)
    set(role ugv)
elseif(CONFIG_APP_ROLE_UAV)
    set(role uav)
elseif(CONFIG_APP_ROLE_MICRO_UAV)
    set(role micro_uav)
endif()
idf_component_register(SRCS "app_main.c" "../apps/${role}/app.c" INCLUDE_DIRS "."
    REQUIRES node_role network_mesh_lite mqtt_serial service_discovery freertos
    PRIV_REQUIRES ble_status)
