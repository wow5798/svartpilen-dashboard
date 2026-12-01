#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "driver/twai.h"
#include "can_bus.h"

bool can_decoder_process(const twai_message_t *message,
                         can_bus_snapshot_t *snapshot);
