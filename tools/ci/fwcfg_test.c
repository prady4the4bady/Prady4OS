/* DDR-1240 2.6: the fw= lines, on the build machine. A line that is read wrongly
 * opens or closes something nobody asked for, so every field is compared. */
#include <stdio.h>
#include "../../user/fwcfg.h"

static int g_bad;

static void good(const char *line, int dir, int action, int proto, const char *addr, int prefix,
                 int lo, int hi, unsigned rate) {
    struct fw_rule r;
    unsigned char a[16];
    if (inet_pton(AF_INET6, addr, a) != 1 || !fw_line(line, &r) || r.dir != dir ||
        r.action != action || r.proto != proto || memcmp(a, r.addr, 16) || r.prefix != prefix ||
        r.port_lo != lo || r.port_hi != hi || r.rate != rate || r.zero || r.hits) {
        printf("[fwcfg] FAIL: read wrongly: %s\n", line);
        g_bad = 1;
    }
}

int main(void) {
    good("in allow tcp 10.0.0.0/8 8007", FW_IN, FW_ALLOW, FW_TCP, "::ffff:10.0.0.0", 104, 8007, 8007, 0);
    good("in allow ping any", FW_IN, FW_ALLOW, FW_PING, "::", 0, 0, 65535, 0);
    good("out drop any [2001:db8::]/32", FW_OUT, FW_DROP, FW_ANY, "2001:db8::", 32, 0, 65535, 0);
    good("out drop udp 192.0.2.7 0-1023", FW_OUT, FW_DROP, FW_UDP, "::ffff:192.0.2.7", 128, 0, 1023, 0);
    good(" in  drop  tcp  [::1]  65535 ", FW_IN, FW_DROP, FW_TCP, "::1", 128, 65535, 65535, 0);
    good("in drop any 0.0.0.0/0", FW_IN, FW_DROP, FW_ANY, "::ffff:0.0.0.0", 96, 0, 65535, 0);

    good("in allow tcp any 8007 rate 50000", FW_IN, FW_ALLOW, FW_TCP, "::", 0, 8007, 8007, 50000);
    good("out allow any [::1]/8 rate 125000000", FW_OUT, FW_ALLOW, FW_ANY, "::1", 8, 0, 65535, 125000000);
    good("out allow udp any rate 8000", FW_OUT, FW_ALLOW, FW_UDP, "::", 0, 0, 65535, 8000);

    static const char *const wrong[] = {
        "in allow tcp any rate", "in allow tcp any 80 rate", "in allow tcp any rate 7999",
        "in allow tcp any rate 125000001", "in allow tcp any rate 9000x", "in drop tcp any rate 9000",
        "in allow ping any rate 9000", "in allow tcp any rate 9000 80", "in allow tcp any 80 fast 9000",
        "", "in", "in allow", "in allow tcp", "on allow tcp any", "in permit tcp any",
        "in allow sctp any", "in allow tcp 10.0.0.0/33", "in allow tcp 10.0.0.0/",
        "in allow tcp 10.0.0", "in allow tcp [2001:db8::]/129", "in allow tcp [2001:db8::",
        "in allow tcp 2001:db8::", "in allow tcp [::1]x", "in allow tcp any 65536",
        "in allow tcp any 9-8", "in allow tcp any 9-", "in allow tcp any -9",
        "in allow tcp any 80x", "in allow ping any 80", "in allow tcp any 80 90",
        "in allow tcp 1.1.1.1111111111111111111111111111111111111111111111111111111111111",
    };
    struct fw_rule r;
    for (unsigned i = 0; i < sizeof wrong / sizeof wrong[0]; i++)
        if (fw_line(wrong[i], &r)) {
            printf("[fwcfg] FAIL: accepted: %s\n", wrong[i]);
            g_bad = 1;
        }

    static struct fw_cfg c;
    fw_cfg_add(&c, "in allow tcp any 80");
    fw_cfg_add(&c, "in allow ping any");
    if (fw_cfg_rules(&c) != 2 || c.r[0].port_lo != 80)
        g_bad = 1, printf("[fwcfg] FAIL: two good lines\n");
    fw_cfg_add(&c, "in allow tpc any 81");
    if (fw_cfg_rules(&c) != 2 || c.r[0].dir != FW_IN || c.r[1].dir != FW_OUT ||
        c.r[0].action != FW_DROP || c.r[1].action != FW_DROP || c.r[0].proto || c.r[1].proto ||
        c.r[0].prefix || c.r[1].prefix || c.r[0].port_lo || c.r[0].port_hi != 65535)
        g_bad = 1, printf("[fwcfg] FAIL: a bad line did not close everything\n");
    memset(&c, 0, sizeof c);
    for (int i = 0; i <= FW_RULES_MAX; i++)
        fw_cfg_add(&c, "in allow ping any");
    if (!c.bad)
        g_bad = 1, printf("[fwcfg] FAIL: more lines than rules were accepted\n");
    if (!g_bad)
        printf("[fwcfg] PASS\n");
    return g_bad;
}
