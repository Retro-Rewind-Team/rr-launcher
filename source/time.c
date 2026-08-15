#include <types.h>
#include <unistd.h>
#include <ogc/lwp_watchdog.h>

#include "time.h"
#include "shutdown.h"

void rrc_usleep(u32 usec)
{
#define LONG_USLEEP  (10 * 1000 * 1000)
#define LONG_UPERIOD (100 * 1000)
#define SHORT_UPERIOD (1000)

    u32 period = usec > LONG_USLEEP ? LONG_UPERIOD : SHORT_UPERIOD;

    for (int i = 0; i < usec / period; i++)
    {
        usleep(period);
        rrc_shutdown_check();
    }

    u32 rem = usec % period;
    if (rem > 0)
    {
        usleep(rem);
        rrc_shutdown_check();
    }
}

rrc_time_tick rrc_gettime(void)
{
    return (rrc_time_tick)gettime();
}