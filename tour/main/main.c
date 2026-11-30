/* The tour firmware. All the work is in common/tab5_core; the demos register
 * themselves (see demos/<name>/), so nothing here changes when a demo is added. */
#include "tab5.h"

void app_main(void)
{
    tab5_app_run();
}
