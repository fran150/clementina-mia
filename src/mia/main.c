#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"

#include <stdio.h>

#include "rom/kernel_data.h"
#include "sys/mia.h"
#include "sys/led.h"
#include "sys/reset.h"
#include "sys/sysmon.h"
#include "sys/version.h"
#include "con/con.h"
#include "input/input.h"
#include "net/wifi.h"
#include "sd/sd.h"
#include "video/video.h"

// Runs while an SD request waits on a slow card: the parts of the main loop
// that never touch the card, so Wi-Fi, video frames to the client and input
// keep working. The rest of the loop still waits: a reset request or a speed
// change would reset or reclock the card mid-transfer, and console commands
// can do either.
static void serve_during_sd_wait(void) {
    mia_input_service();
    cyw43_arch_poll();
    mia_video_service();
}

int main(void) {
    // Before anything deepens the stack or mia_init() starts core 1.
    sysmon_init();
    stdio_init_all();
    mia_prepare_reset_lines();
    // Deselect the SD card before the boot delay: a reboot leaves CS floating.
    mia_sd_prepare_pins();

    sleep_ms(2000);

    configure_onboard_led();

    printf("Initializing MIA...\n\n");
    mia_net_wifi_init();
    mia_init();
    mia_sd_set_wait_service(serve_during_sd_wait);

    printf("MIA %s ready, ROM " KERNEL_VERSION_FORMAT ". Type 'help' for commands.\n",
           mia_version, KERNEL_VERSION_ARGS);
    sysmon_loop_start();

    while (true) {
        // The sysmon laps time each part of the pass for `status sys`;
        // mia_service() laps its own SD part.
        mia_handle_reset_request();
        mia_service();
        cyw43_arch_poll();
        sysmon_lap(SYSMON_WIFI);
        mia_video_service();
        sysmon_lap(SYSMON_VIDEO);

        con_process();
        sysmon_lap(SYSMON_CONSOLE);
        sysmon_pass_end();

        tight_loop_contents();
    }
}
