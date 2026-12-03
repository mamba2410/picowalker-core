/// @file picowalker.c

#include <stdbool.h>
#include <stdint.h>

#include "accel.h"
#include "audio.h"
#include "buttons.h"
#include "debug_log.h"
#include "eeprom.h"
#include "eeprom_map.h"
#include "globals.h"
#include "ir/ir.h"
#include "picowalker_core.h"
#include "picowalker_structures.h"
#include "power.h"
#include "rand.h"
#include "screen.h"
#include "states.h"
#include "timer.h"
#include "utils.h"

struct {
    uint32_t now;
    uint32_t prev_screen_redraw;
    uint32_t prev_accel_check;
} walker_timings;

pw_state_t a1, a2;
pw_state_t *current_state = &a1, *pending_state = &a2;
screen_flags_t screen_flags;
uint8_t pw_color_mode = 0;
bool pw_is_walking = false;
pw_buttons_t pending_input = 0;

void (*pw_current_loop)(void);

void pw_sleep_loop();
void pw_normal_loop();

void pw_setup() {
    // Setup IR uart and rx interrupts
    pw_power_init();
    pw_eeprom_init();
    pw_accel_init();
    pw_ir_init();
    pw_button_init();
    pw_screen_init();
    pw_audio_init();
    pw_srand(0x12345678);

    pw_log_info("Peripherals initialised!\n");

    if (!pw_eeprom_check_for_nintendo()) {
        pw_log_info("No \"nintendo\" found! Initialising EEPROM\n");
        pw_eeprom_reset(true, true);
    }

    int read_res;
    read_res = pw_eeprom_read_walker_info(&walker_info_cache);
    if (read_res < 0) {
        pw_log_warn("Couldn't read walker info\n");
    }
    read_res = pw_eeprom_read_health_data(&health_data_cache);
    if (read_res < 0) {
        pw_log_warn("Couldn't read health data\n");
    }

    uint8_t loaded_volume = (health_data_cache.settings & SETTINGS_SOUND_MASK) >> SETTINGS_SOUND_OFFSET;
    if (loaded_volume > VOLUME_FULL) {
        loaded_volume = VOLUME_FULL;
    }
    pw_audio_set_volume(loaded_volume);
    pw_screen_set_brightness((health_data_cache.settings & SETTINGS_SHADE_MASK) >> SETTINGS_SHADE_OFFSET);
    pw_color_mode = health_data_cache.color_mode;

    if (walker_info_cache.flags & WALKER_INFO_FLAG_INIT) {
        current_state->sid = STATE_SPLASH;
        pending_state->sid = STATE_SPLASH;
    } else {
        current_state->sid = STATE_FIRST_COMMS;
        pending_state->sid = STATE_FIRST_COMMS;
    }

    pw_time_init_rtc(health_data_cache.last_sync);

    walker_timings.now = pw_time_get_us();
    walker_timings.prev_accel_check = 0;

    // Initialise the first states
    pw_screen_clear();
    STATE_FUNCS[current_state->sid].init(current_state, &screen_flags);
    STATE_FUNCS[current_state->sid].draw_init(current_state, &screen_flags);

    pw_current_loop = pw_normal_loop;
    pw_log_info("Setup done, starting loop\n");
}

bool is_in_time_sensitive_state(pw_state_id_t state) {
    return (state == STATE_COMMS || state == STATE_FIRST_COMMS);
}

void pw_normal_loop() {
    uint64_t td;

    // Skip accel/battery checks if we can't afford to hang around

    if (!is_in_time_sensitive_state(current_state->sid)) {
        walker_timings.now = pw_time_get_us();
        td = (walker_timings.prev_accel_check > walker_timings.now)
                 ? (walker_timings.prev_accel_check - walker_timings.now)
                 : (walker_timings.now - walker_timings.prev_accel_check);
        if (td > ACCEL_NORMAL_SAMPLE_TIME_US) {
            walker_timings.prev_accel_check = walker_timings.now;
            pw_accel_process_steps();

            // (void)pw_power_process_battery();
        }
    }

    // Update power management
    pw_power_update();

    if (pending_input != 0) {
        STATE_FUNCS[current_state->sid].input(current_state, &screen_flags, pending_input);
        pending_input = 0;
    }

    // Run current state's event loop
    STATE_FUNCS[current_state->sid].loop(current_state, pending_state, &screen_flags);

    // TODO: invalid sid checking
    if (pending_state->sid != current_state->sid) {
        STATE_FUNCS[current_state->sid].deinit(current_state, &screen_flags);

        pw_state_t *tmp = current_state;
        current_state = pending_state;
        pending_state = tmp;

        *pending_state = (pw_state_t){0};  // clang-format why
        pending_state->sid = current_state->sid;

        pw_screen_clear();
        STATE_FUNCS[current_state->sid].init(current_state, &screen_flags);
        STATE_FUNCS[current_state->sid].draw_init(current_state, &screen_flags);
    }

    // Update screen since (presumably) we aren't doing anything time-critical
    walker_timings.now = pw_time_get_us();
    td = (walker_timings.prev_screen_redraw > walker_timings.now)
             ? (walker_timings.prev_screen_redraw - walker_timings.now)
             : (walker_timings.now - walker_timings.prev_screen_redraw);

    if (td > SCREEN_REDRAW_DELAY_US || PW_GET_REQUEST(current_state->requests, PW_REQUEST_REDRAW)) {
        walker_timings.prev_screen_redraw = walker_timings.now;
        STATE_FUNCS[current_state->sid].draw_update(current_state, &screen_flags);
        screen_flags.frame = (screen_flags.frame + 1) % 4;
        PW_CLR_REQUEST(current_state->requests, PW_REQUEST_REDRAW);

        // Draw low battery
        if (power_context.show_battery_low_icon) {
            if ((screen_flags.frame / 2) == 0) {
                pw_screen_draw_from_eeprom(
                    0, 0, 8, 8, PW_EEPROM_ADDR_IMG_LOW_BATTERY, PW_EEPROM_SIZE_IMG_LOW_BATTERY, true);
            } else {
                pw_screen_clear_area(0, 0, 8, 8);
            }
        }
    }

    // TODO: Make this a dedicated RTC poll rather than relying on the sleep infrastructure
    pw_wake_reason_t wake_reason = pw_power_get_wake_reason();
    if (wake_reason & PW_WAKE_REASON_RTC) {
        pw_power_clear_wake_reason(PW_WAKE_REASON_RTC);
        pw_rtc_regular_processing();
        pw_accel_process_steps();
    }

    // Check if we should sleep
    if (pw_power_should_sleep()) {
        pw_log_info("Sleep timeout hit, entering sleep\n");
        pw_current_loop = pw_sleep_loop;

        // Put peripherals to sleep
        pw_screen_sleep();
        pw_ir_sleep();

        // Pass control to "driver" and enter sleep
        // Driver should bring all clocks, hardware etc back to how it was left
        pw_power_enter_sleep();

        // Re-draw the screen
        // STATE_FUNCS[current_state->sid].draw_init(current_state, &screen_flags);

        // We are very unlikely to return
    }
}

/**
 * Loop to be run when we are in sleep mode
 * Start as if we just woke up because in some scenarios (rp2350) this is what happens
 */
void pw_sleep_loop() {
    pw_wake_reason_t wake_reason = pw_power_get_wake_reason();
    bool deep_sleep = true;

    if (wake_reason & PW_WAKE_REASON_BATTERY) {
        // pw_log_debug("Wake because battery\n");
        // pw_power_start_measurement();
        // power_context.last_bat_check = pw_now_us();
        // while(!pw_power_result_available());
        pw_power_update();
        deep_sleep = true;
        // uint8_t battery_level = pw_power_process_battery();
    }

    if (wake_reason & PW_WAKE_REASON_RTC) {
        // pw_log_debug("Wake because RTC\n");
        pw_rtc_regular_processing();
        pw_power_update();
        pw_power_start_measurement();
        // power_context.last_bat_check = pw_now_us();
        power_context.last_bat_check = pw_time_get_us();
        // Wait until its finished
        // TODO: Figure out how to go to sleep until its done
        // while(!pw_power_result_available());
        // uint8_t battery_level = pw_power_process_battery();
        // pw_log_debug("RTC wake checked battery: %d%%\n", battery_level);
        // deep_sleep = false;
        // pw_log_debug("Waiting for battery\n");
        // pw_power_light_sleep_for(500);
        // pw_power_update();
        deep_sleep = false;
    }

    if (wake_reason & PW_WAKE_REASON_ACCEL) {
        // pw_log_debug("Wake because accel\n");
        pw_accel_process_steps();
    }

    if (wake_reason & PW_WAKE_REASON_BUTTON) {
        // pw_log_debug("Wake because button\n");

        // sleep_ms(1000);
        pw_power_light_sleep_for(1000);
        bool pressed = pw_button_is_pressed(PW_BUTTON_M);

        if (pressed) {
            pw_accel_process_steps();
            pw_screen_wake();
            pw_screen_set_brightness((health_data_cache.settings & SETTINGS_SHADE_MASK) >> SETTINGS_SHADE_OFFSET);
            pw_screen_clear();

            if (current_state->sid == STATE_COMMS || current_state->sid == STATE_FIRST_COMMS) {
                pw_ir_wake();
            }

            // Re-draw the screen
            STATE_FUNCS[current_state->sid].draw_init(current_state, &screen_flags);
            pw_current_loop = pw_normal_loop;
            return;
        }
    }

    if (wake_reason == 0) {
        pw_log_error("Awake with no reason\n");
    }

    // If nothing else to do, we go back to sleep
    if (deep_sleep) {
        pw_power_enter_sleep();
    } else {
        pw_power_light_sleep_for(500);
    }
}

void pw_state_handle_input(pw_buttons_t b) {
    pending_input = b;
    // STATE_FUNCS[current_state->sid].input(current_state, &screen_flags, b);
}

void pw_ir_loop() {
}

/**
 *  Entry for the picowalker
 */
void pw_run() {
    pw_setup();

    // Event loop
    // BEWARE: Could (WILL) receive interrupts during this time
    while (true) {
        // pw_normal_loop();
        pw_current_loop();
    }
}
