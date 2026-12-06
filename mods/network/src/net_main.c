// SPDX-License-Identifier: AGPL-3.0-or-later
/* udhcpc runs this program as its script (wifi_dhcp.c); `network page` is the goggles' Network page
 * (page/net_page.c, left out of the host tests' build); otherwise it is the command line (net_cli.c). */
#include <string.h>

#include "net_internal.h"

int net_page(void) __attribute__((weak));

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "page") && net_page) return net_page();
    int dhcp = wifi_dhcp_event(argc, argv);
    return dhcp >= 0 ? dhcp : net_cli(argc, argv);
}
