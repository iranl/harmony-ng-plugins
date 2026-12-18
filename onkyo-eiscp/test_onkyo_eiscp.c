/* Host self-check of the eISCP framing and message parser, the state and input mapping and
 * the devices.json reader:
 *   gcc -Wall -Werror -Wno-unused-function -Icommon onkyo-eiscp/test_onkyo_eiscp.c -o /tmp/t && /tmp/t
 */
#include <assert.h>
#define main onkyo_main
#include "onkyo_eiscp.c"
#undef main

static size_t packet_msg(const char *msg, char *out, size_t out_sz) {
    const char *data = msg;
    size_t dn = strlen(data);
    assert(dn + 16 <= out_sz);
    memcpy(out, "ISCP", 4);
    out[4] = 0; out[5] = 0; out[6] = 0; out[7] = 16;
    out[8] = (char)((dn >> 24) & 0xff);
    out[9] = (char)((dn >> 16) & 0xff);
    out[10] = (char)((dn >> 8) & 0xff);
    out[11] = (char)(dn & 0xff);
    out[12] = 1; out[13] = 0; out[14] = 0; out[15] = 0;
    memcpy(out + 16, data, dn);
    return dn + 16;
}

static void test_packets(void) {
    char pkt[128];
    size_t n = eiscp_packet(pkt, sizeof(pkt), "PWR01");
    const unsigned char expect[] = {'I','S','C','P',0,0,0,16, 0,0,0,8, 1,0,0,0, '!','1','P','W','R','0','1','\r'};
    assert(n == sizeof(expect) && memcmp(pkt, expect, sizeof(expect)) == 0);
    n = eiscp_packet(pkt, sizeof(pkt), "MVL2A");
    assert(n == 24 && pkt[11] == 8 && memcmp(pkt + 16, "!1MVL2A\r", 8) == 0);
    n = eiscp_packet(pkt, sizeof(pkt), "SLIQSTN");
    assert(n == 26 && pkt[11] == 10 && memcmp(pkt + 16, "!1SLIQSTN\r", 10) == 0);
    assert(raw_eiscp_ok("LMD0B"));
    assert(!raw_eiscp_ok("LM"));
    assert(!raw_eiscp_ok("LMD\rX"));
    printf("  PASS eISCP packets\n");
}

static void test_parser_and_state(void) {
    onkyo_dev_t d;
    memset(&d, 0, sizeof(d));
    d.sock = 42; /* not used: these messages send nothing; a failed send would close it */
    d.port = DEFAULT_PORT;
    dev_reset_state(&d);
    char buf[512];
    char m[128];
    size_t len = 0;

    /* merged: a reply followed by a message padded to 64 bytes with NULs */
    size_t ml = packet_msg("!1PWR01\x1a\r\n", m, sizeof(m));
    memcpy(buf + len, m, ml); len += ml;
    {
        char big[16 + 64];
        memset(big, 0, sizeof(big));
        memcpy(big, "ISCP", 4);
        big[7] = 16;
        big[11] = 64;
        big[12] = 1;
        memcpy(big + 16, "!1AMT01\x1a\r\n", 10);
        memcpy(buf + len, big, sizeof(big)); len += sizeof(big);
    }
    /* split packets */
    ml = packet_msg("!1MVL38\x1a\r\n", m, sizeof(m));
    memcpy(buf + len, m, ml); len += ml;
    ml = packet_msg("!1SLI02\x1a\r\n", m, sizeof(m));
    memcpy(buf + len, m, ml); len += ml;

    for (size_t i = 0; i < len; i += 7) {
        size_t chunk = len - i < 7 ? len - i : 7;
        memcpy(d.rx + d.rx_len, buf + i, chunk);
        d.rx_len += chunk;
        process_rx(&d);
    }
    assert(d.power == 1 && d.muted == 1 && d.volume == 56 && d.selector == 2);
    assert(d.rx_len == 0);

    /* a message with a leading noise byte is resynchronised */
    memcpy(d.rx, "xx", 2);
    d.rx_len = 2;
    memcpy(d.rx + d.rx_len, m, ml);
    d.rx_len += ml;
    process_rx(&d);
    assert(d.selector == 2 && d.rx_len == 0);

    /* last fragment arrives later */
    ml = packet_msg("!1PWR00\x1a\r\n", m, sizeof(m));
    memcpy(d.rx, m, 10);
    d.rx_len = 10;
    process_rx(&d);
    assert(d.power == 1);
    memcpy(d.rx + d.rx_len, m + 10, ml - 10);
    d.rx_len += ml - 10;
    process_rx(&d);
    assert(d.power == 0);

    /* state messages */
    assert(strcmp(power_toggle_msg(1), "PWR00") == 0);
    assert(strcmp(power_toggle_msg(0), "PWR01") == 0);
    assert(power_toggle_msg(-1) == NULL);
    apply_message(&d, "MVLN/A");
    assert(d.volume == -1);
    apply_message(&d, "PWRN/A");
    assert(d.power == -1);
    apply_message(&d, "SLI2B");
    assert(d.selector == 0x2b);
    printf("  PASS eISCP stream parser and state\n");
}

static void test_inputs(void) {
    onkyo_dev_t d;
    memset(&d, 0, sizeof(d));
    char name[64];
    /* no configured list: the canonical eISCP name */
    assert(input_name_for(&d, 0x02, name, sizeof(name)) == 0 && strcmp(name, "Game") == 0);
    assert(input_name_for(&d, 0x23, name, sizeof(name)) == 0 && strcmp(name, "TV/CD") == 0);
    assert(input_name_for(&d, 0x7f, name, sizeof(name)) == -1);

    /* configured names as the stock migration writes them, or user labels */
    snprintf(d.inputs[0], 64, "BD/DVD");
    snprintf(d.inputs[1], 64, "Game");
    snprintf(d.inputs[2], 64, "TV/CD");
    snprintf(d.inputs[3], 64, "Tuner");
    d.ninputs = 4;
    assert(input_name_for(&d, 0x10, name, sizeof(name)) == 0 && strcmp(name, "BD/DVD") == 0);
    assert(input_name_for(&d, 0x02, name, sizeof(name)) == 0 && strcmp(name, "Game") == 0);
    assert(input_name_for(&d, 0x23, name, sizeof(name)) == 0 && strcmp(name, "TV/CD") == 0);
    assert(input_name_for(&d, 0x24, name, sizeof(name)) == 0 && strcmp(name, "Tuner") == 0);
    assert(input_name_for(&d, 0x2b, name, sizeof(name)) == -1);
    printf("  PASS input name mapping\n");
}

static void test_devices_json(void) {
    const char *json =
        "{\n"
        "\t\"version\": 1,\n"
        "\t\"devices\": [\n"
        "\t\t{\"id\": \"1\", \"name\": \"TV\", \"plugin\": \"samsung-tv\", \"config\": {\"host\": \"10.0.0.5\", \"port\": 8002}},\n"
        "\t\t{\"id\": \"5\", \"name\": \"Onkyo TX-NR609\", \"plugin\": \"onkyo-eiscp\", \"type\": \"plugin:onkyo-eiscp\",\n"
        "\t\t \"config\": {\"host\": \"192.0.2.10\", \"port\": 60128},\n"
        "\t\t \"inputs\": [{\"name\": \"Game\", \"command\": \"InputGame\"}, {\"name\": \"TV/CD\", \"command\": \"InputTv/Cd\"}],\n"
        "\t\t \"commands\": [{\"name\": \"PowerOn\", \"keyCode\": \"PLUGIN:onkyo-eiscp:PowerOn\", \"range\": [0, 100]}]},\n"
        "\t\t{\"id\": \"6\", \"name\": \"Old\", \"type\": \"plugin:onkyo-eiscp\", \"config\": {\"host\": \"recv.local\", \"port\": \"60129\"}},\n"
        "\t\t{\"id\": 7, \"plugin\": \"onkyo-eiscp\", \"config\": {\"host\": \"192.0.2.11\"}}\n"
        "\t]\n"
        "}\n";
    onkyo_dev_t out[MAX_DEVS];
    int n = 0;
    assert(parse_devices_json(json, out, MAX_DEVS, &n) == 0);
    assert(n == 3);
    assert(strcmp(out[0].device_id, "5") == 0 && strcmp(out[0].host, "192.0.2.10") == 0);
    assert(out[0].port == 60128 && out[0].ninputs == 2);
    assert(strcmp(out[0].inputs[0], "Game") == 0 && strcmp(out[0].inputs[1], "TV/CD") == 0);
    assert(strcmp(out[1].device_id, "6") == 0 && strcmp(out[1].host, "recv.local") == 0 && out[1].port == 60129);
    assert(strcmp(out[2].device_id, "7") == 0 && out[2].port == 60128 && out[2].ninputs == 0);
    assert(out[0].sock == -1 && out[0].power == -1);

    assert(parse_devices_json("not json", out, MAX_DEVS, &n) != 0);
    assert(parse_devices_json("{\"devices\": [{\"id\": \"1\", \"plugin\": \"onkyo-eiscp\", \"config\": {\"host\": \"a\"}}", out, MAX_DEVS, &n) != 0);
    printf("  PASS devices.json reader\n");
}

int main(void) {
    printf("[*] onkyo_eiscp unit tests\n");
    test_packets();
    test_parser_and_state();
    test_inputs();
    test_devices_json();
    printf("[+] onkyo_eiscp unit tests passed\n");
    return 0;
}
