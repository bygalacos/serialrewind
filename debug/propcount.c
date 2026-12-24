/* propcount -- print the bionic "generation" count of one or more properties.
 *
 * The value (what `getprop` shows) is NOT the count. Each property carries a
 * serial whose bits hold a generation counter that rises on every write; this
 * prints that counter, which is what serialrewind targets.
 *
 * Build in Termux:   pkg install clang && clang -O2 propcount.c -o propcount
 * Run:               ./propcount dev.bootcomplete sys.boot_completed init.svc.zygote
 */
#include <stdio.h>
#include <stdint.h>
#include <sys/system_properties.h>

static void cb(void *cookie, const char *name, const char *value, uint32_t serial) {
    (void)cookie;
    unsigned count = (serial >> 1) & 0x7fffu;   /* same extraction serialrewind uses */
    printf("%-24s value=\"%s\"  serial=0x%08x  count=%u\n", name, value, serial, count);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <property> [property ...]\n", argv[0]);
        return 2;
    }
    for (int i = 1; i < argc; i++) {
        const prop_info *pi = __system_property_find(argv[i]);
        if (!pi) { printf("%-24s (absent)\n", argv[i]); continue; }
        __system_property_read_callback(pi, cb, NULL);
    }
    return 0;
}
