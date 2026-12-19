/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "rate_limiter.h"
#include <stdio.h>

int main(void)
{
    rl_config config = {.algorithm = RL_TOKEN, .rate = 5, .capacity = 10};
    rl_limiter *client = rl_create(config);
    if (!client) {
        perror("rl_create");
        return 1;
    }
    rl_result result = rl_acquire(client, 1.0, 0.0, NULL);
    printf("Granted: %s\n", result == RL_GRANTED ? "yes" : "no");
    rl_destroy(client);
    return result == RL_GRANTED ? 0 : 1;
}
