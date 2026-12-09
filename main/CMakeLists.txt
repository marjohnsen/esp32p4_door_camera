idf_component_register(
    SRCS "main.c" "wifi.c" "signaling.c" "sdp.c" "webrtc.c" "peer_transport.c" "video.c" "audio.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_driver_gpio esp_driver_i2c esp_driver_i2s esp_event esp_http_server
                  esp_netif esp_timer esp_wifi json nvs_flash espressif__esp_libsrtp
)

# esp_peer 1.5.8 exposes neither a serialized SRTP sender nor a datagram pacer.
# Keep its UDP address handling, retry policy and packet cache. Interpose only
# at the library boundaries that carry complete packets.
idf_component_get_property(peer_dir espressif__esp_peer COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${peer_dir}/src/transport")
target_link_options(${COMPONENT_LIB} INTERFACE
    -Wl,--wrap=srtp_protect -Wl,--wrap=srtp_protect_rtcp -Wl,--wrap=udp_socket_sendto)
