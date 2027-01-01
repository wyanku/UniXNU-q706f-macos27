// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include "../package/display27/power/Q706fBatteryBoard.h"

int main(void) {
    // BQ27541 temperature: 2905 dK = 17.4 C -> 1740 centi-C -> 2905 dK
    assert(bq27541_temp_centi_c(2905u) == 1740);
    assert(battery_temp_deci_kelvin(1740) == 2905);
    assert(bq27541_current_ma(427u) == 427);
    assert(bq27541_current_ma((uint16_t)(int16_t)-650) == -650);
    assert(bq27541_valid_sample(44u, 3870, 8771u) == 1);
    assert(bq27541_valid_sample(101u, 3870, 8771u) == 0);
    assert(bq27541_valid_sample(44u, 1500, 8771u) == 0);
    assert(bq27541_valid_sample(44u, 3870, 500u) == 0);

    // GENI I2C15 command & pinmux encoding
    assert(bat_pin_cfg(BAT_FUNC_QUP15, BAT_DRIVE_2MA, BAT_PULL_NONE, 0u) == 0x4u);
    assert(bat_geni_i2c_cmd(BAT_GENI_I2C_CMD_WRITE, BQ27541_I2C_ADDR, BAT_GENI_I2C_STOP_STRETCH) ==
           ((1u << 27) | (0x55u << 9) | 4u));
    assert(bat_geni_i2c_cmd(BAT_GENI_I2C_CMD_READ, BQ27541_I2C_ADDR, 0u) ==
           ((2u << 27) | (0x55u << 9)));

    // Remaining time & adapter watts
    assert(battery_estimate_minutes(50u, 0, -1000, 10000u) == 300u);
    assert(battery_estimate_minutes(50u, 1, 2000, 10000u) == 150u);
    assert(battery_adapter_watts(1, 3870, 427) == 5u);
    assert(battery_adapter_watts(1, 4200, 5000) == 21u);
    assert(battery_adapter_watts(0, 4200, 5000) == 0u);

    // SMB5 fallback decoding & watchdog check
    assert(battery_percent(0u) == 0u);
    assert(battery_percent(255u) == 100u);
    assert(battery_effective_percent(1u, 3850) == 2u);
    assert(battery_wdog_needs_pet(BAT_SMB_WD_EN_ON_PLUGIN, 1) == 1);
    assert(battery_wdog_needs_pet(BAT_SMB_WD_EN_ON_PLUGIN, 0) == 0);

    printf("[PASS] Q706fBatteryBoardTest verified BQ27541 + I2C15 + SMB5 decoders\n");
    return 0;
}
