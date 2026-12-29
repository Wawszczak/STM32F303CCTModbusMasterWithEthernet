/*
 * Host tests for Core/Src/config_parser.c (TFTP <MAC>.cfg parser).
 */
#include "test.h"
#include "config_parser.h"

static int parse(const char *s, DeviceConfig *cfg)
{
    return config_parse(s, (uint16_t)strlen(s), cfg);
}

static void full_config_lf(void)
{
    DeviceConfig c;
    const char *s =
        "# device 02:19:00:2A:00:01\n"
        "mqtt_broker=192.168.77.1\n"
        "mqtt_port=1884\n"
        "mqtt_topic_prefix=plant/line1\n"
        "slave=1,3,0,4\n"
        "slave=17,4,100,8\n";
    CHECK_EQ(parse(s, &c), 0);
    CHECK_STR(c.mqtt_broker, "192.168.77.1");
    CHECK_EQ(c.mqtt_port, 1884);
    CHECK_STR(c.mqtt_topic_prefix, "plant/line1");
    CHECK_EQ(c.slave_count, 2);
    CHECK_EQ(c.slaves[0].id, 1);
    CHECK_EQ(c.slaves[0].function, 3);
    CHECK_EQ(c.slaves[0].start_reg, 0);
    CHECK_EQ(c.slaves[0].reg_count, 4);
    CHECK_EQ(c.slaves[1].id, 17);
    CHECK_EQ(c.slaves[1].function, 4);
    CHECK_EQ(c.slaves[1].start_reg, 100);
    CHECK_EQ(c.slaves[1].reg_count, 8);
}

static void crlf_spaces_comments_no_trailing_newline(void)
{
    DeviceConfig c;
    const char *s =
        "\r\n   # comment\r\n"
        "  mqtt_broker =  10.0.0.5  \r\n"
        "\r\n"
        "slave= 2,1,10,8";          /* last line without newline */
    CHECK_EQ(parse(s, &c), 0);
    CHECK_STR(c.mqtt_broker, "10.0.0.5");
    CHECK_EQ(c.mqtt_port, 1883);                  /* default */
    CHECK_STR(c.mqtt_topic_prefix, "");
    CHECK_EQ(c.slave_count, 1);
    CHECK_EQ(c.slaves[0].function, 1);
}

static void missing_broker_fails(void)
{
    DeviceConfig c;
    CHECK_EQ(parse("slave=1,3,0,1\n", &c), -1);
}

static void missing_slaves_fails(void)
{
    DeviceConfig c;
    CHECK_EQ(parse("mqtt_broker=1.2.3.4\n", &c), -1);
}

static void invalid_slave_id_and_count_rejected(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "slave=0,3,0,1\n"       /* id 0 = broadcast, not pollable */
        "slave=248,3,0,1\n"     /* id > 247 */
        "slave=1,3,0,0\n"       /* count 0 */
        "slave=1,3,0,61\n"      /* count > MODBUS_MAX_REGS */
        "slave=1,4,0,61\n"      /* the same for input registers */
        "slave=1,1,0,33\n"      /* count > MODBUS_MAX_BITS */
        "slave=1,2,0,33\n"
        "slave=1,3,0\n"         /* too few fields */
        "slave=5,3,0,2\n";      /* the only valid one */
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.slave_count, 1);
    CHECK_EQ(c.slaves[0].id, 5);
}

/* Coils / discrete inputs go up to MODBUS_MAX_BITS (Thessla: 11 and 12) */
static void long_bit_lines_accepted(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "slave=10,1,0,11\n"
        "slave=10,2,100,12\n"
        "slave=11,1,0,32\n";
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.slave_count, 3);
    CHECK_EQ(c.slaves[0].reg_count, 11);
    CHECK_EQ(c.slaves[1].reg_count, 12);
    CHECK_EQ(c.slaves[2].reg_count, 32);
}

/* Inverters are read in blocks: up to MODBUS_MAX_REGS registers per line,
 * any type; the last register still within 65535 */
static void long_register_lines_accepted(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "slave=1,4,0,60\n"
        "slave=1,3,65476,60\n"
        "slave=2,3,100,60,,5s,int32_swap\n"
        "slave=2,4,200,60,0.5,,float32\n"
        "slave=2,4,300,59,,,int32\n";   /* odd count for a 32-bit type: skipped */
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.slave_count, 4);
    for (int i = 0; i < 4; i++) CHECK_EQ(c.slaves[i].reg_count, 60);
    CHECK_EQ(c.slaves[1].start_reg, 65476);
    CHECK_EQ(c.slaves[2].value_type, MB_TYPE_INT32_SWAP);
    CHECK_EQ(c.slaves[3].value_type, MB_TYPE_FLOAT32);
}

/* n lines of `count` with function `fc`, then `extra`; parse result */
static int parse_pool(int n, int fc, int count, const char *extra, DeviceConfig *c)
{
    static char s[CONFIG_FILE_MAX];
    size_t len = (size_t)snprintf(s, sizeof s, "mqtt_broker=1.2.3.4\n");
    for (int i = 0; i < n; i++)
        len += (size_t)snprintf(s + len, sizeof s - len, "slave=%d,%d,%d,%d\n", i + 1, fc, i * 100, count);
    snprintf(s + len, sizeof s - len, "%s", extra);
    return parse(s, c);
}

/* All lines together read at most MODBUS_POOL_SLOTS registers / coils: one
 * more and the whole config is refused, not cut short */
static void register_pool_limit(void)
{
    DeviceConfig c;
    _Static_assert(MODBUS_POOL_SLOTS == 384, "the numbers below assume 384");
    CHECK_EQ(parse_pool(6, 3, 60, "slave=7,4,0,24\n", &c), 0);          /* 360 + 24 = 384 */
    CHECK_EQ(c.slave_count, 7);
    CHECK_EQ(parse_pool(6, 3, 60, "slave=7,4,0,25\n", &c), -1);         /* 385 */
    CHECK_EQ(parse_pool(12, 1, 32, "", &c), 0);                          /* coils: one slot each */
    CHECK_EQ(parse_pool(12, 2, 32, "slave=99,1,0,1\n", &c), -1);
    CHECK_EQ(parse_pool(64, 3, 6, "", &c), 0);                           /* 64 x 6 = 384 */
    CHECK_EQ(parse_pool(64, 3, 6, "slave=99,3,0,1\n", &c), -1);          /* 65 lines anyway */
    CHECK_EQ(parse_pool(63, 3, 6, "slave=99,3,0,7\n", &c), -1);          /* 385 in 64 lines */
    /* a skipped (bad) line takes no slots */
    CHECK_EQ(parse_pool(6, 3, 60, "slave=7,3,0,24\nslave=8,3,0,61\n", &c), 0);
    CHECK_EQ(c.slave_count, 7);
}

static void float32_types_and_decimal_deadband(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "slave=30,4,0,4,0.5,,float32\n"
        "slave=30,3,10,2,,10s,Float32_Swap\n"
        "slave=31,4,0,2,100,,float32\n"
        "slave=31,4,2,2,.25,,float32\n"
        "slave=31,4,4,2,1000000.,,float32\n"
        "slave=40,3,0,2,0.5\n"                 /* decimal deadband needs float32 */
        "slave=40,3,0,2,1.5,,int32\n"
        "slave=41,4,0,2,1e3,,float32\n"        /* no exponent form */
        "slave=41,4,0,2,-1,,float32\n"
        "slave=41,4,0,2,.,,float32\n"
        "slave=41,4,0,2,1.2.3,,float32\n"
        "slave=41,4,0,2,1234567890,,float32\n"  /* 10 digits */
        "slave=41,4,0,3,,,float32\n"           /* odd count */
        "slave=41,1,0,2,,,float32\n";          /* coils are bits */
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.slave_count, 5);
    CHECK_EQ(c.slaves[0].value_type, MB_TYPE_FLOAT32);
    CHECK_EQ(c.slaves[0].deadband, mb_bf16_from_float(0.5f));
    CHECK(mb_float_from_bf16(c.slaves[0].deadband) == 0.5f);
    CHECK_EQ(c.slaves[1].value_type, MB_TYPE_FLOAT32_SWAP);
    CHECK_EQ(c.slaves[1].deadband, 0);
    CHECK(mb_float_from_bf16(c.slaves[2].deadband) == 100.0f);
    CHECK(mb_float_from_bf16(c.slaves[3].deadband) == 0.25f);
    float big = mb_float_from_bf16(c.slaves[4].deadband);   /* ~3 significant digits */
    CHECK(big > 995000.0f && big < 1005000.0f);
}

/* ModbusTask only polls (read functions 1-4) and calls
 * modbus_constructRawFrame(..., writeRegisters = NULL). A write function
 * (5/6/15/16) in the config would make it dereference NULL and put garbage
 * write frames on the RS-485 bus, so the parser must reject it. */
static void write_or_unknown_function_rejected(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "slave=1,5,0,1\n"
        "slave=1,6,0,1\n"
        "slave=1,15,0,1\n"
        "slave=1,16,0,1\n"
        "slave=1,0,0,1\n"
        "slave=1,259,0,1\n"     /* would truncate to 3 in uint8_t */
        "slave=2,4,0,1\n";
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.slave_count, 1);
    CHECK_EQ(c.slaves[0].id, 2);
}

static void start_register_out_of_range_rejected(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "slave=1,3,-1,1\n"
        "slave=1,3,65536,1\n"
        "slave=1,3,65535,2\n"   /* 65535 + 2 regs runs past the address space */
        "slave=1,3,65534,2\n";  /* last valid window */
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.slave_count, 1);
    CHECK_EQ(c.slaves[0].start_reg, 65534);
}

static void build_slaves(char *s, int n)
{
    strcpy(s, "mqtt_broker=1.2.3.4\n");
    for (int i = 1; i <= n; i++) {
        char line[32];
        snprintf(line, sizeof line, "slave=%d,3,0,1\n", i);
        strcat(s, line);
    }
}

static void slave_list_full_accepted(void)
{
    DeviceConfig c;
    static char s[CONFIG_FILE_MAX];
    build_slaves(s, MODBUS_MAX_SLAVES);
    CHECK(strlen(s) < CONFIG_FILE_MAX);
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.slave_count, MODBUS_MAX_SLAVES);
    CHECK_EQ(c.slaves[MODBUS_MAX_SLAVES - 1].id, MODBUS_MAX_SLAVES);
}

/* silently dropping lines would leave outputs dead with no error: refuse */
static void too_many_slave_lines_refused(void)
{
    DeviceConfig c;
    static char s[CONFIG_FILE_MAX];
    build_slaves(s, MODBUS_MAX_SLAVES + 1);
    CHECK_EQ(parse(s, &c), -1);
}

static void value_types(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "slave=1,3,0,2\n"
        "slave=2,3,0,2,,,uint16\n"
        "slave=3,4,0,2,,,INT16\n"
        "slave=4,3,18,6,,30s,int32_swap\n"
        "slave=5,3,0,2,,,uint32\n"
        "slave=6,3,0,2,,,int32\n"
        "slave=7,4,0,8,,,uint32_swap\n";
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.slave_count, 7);
    CHECK_EQ(c.slaves[0].value_type, MB_TYPE_UINT16);
    CHECK_EQ(c.slaves[1].value_type, MB_TYPE_UINT16);
    CHECK_EQ(c.slaves[2].value_type, MB_TYPE_INT16);
    CHECK_EQ(c.slaves[3].value_type, MB_TYPE_INT32_SWAP);
    CHECK_EQ(c.slaves[3].interval_ms, 30000);
    CHECK_EQ(c.slaves[4].value_type, MB_TYPE_UINT32);
    CHECK_EQ(c.slaves[5].value_type, MB_TYPE_INT32);
    CHECK_EQ(c.slaves[6].value_type, MB_TYPE_UINT32_SWAP);
}

static void bad_value_types_rejected(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "slave=1,3,0,3,,,int32\n"        /* odd count: half a value */
        "slave=2,1,0,2,,,int16\n"        /* coils are bits */
        "slave=3,2,0,2,,,uint32\n"       /* discrete inputs too */
        "slave=4,3,0,4,,,float64\n"      /* unknown type */
        "slave=5,3,0,2,,,int32,,\n"      /* ninth field */
        "slave=6,3,0,2,,,uint16\n";
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.slave_count, 1);
    CHECK_EQ(c.slaves[0].id, 6);
}

static void overlong_line_skipped_not_split(void)
{
    DeviceConfig c;
    char s[400] = "mqtt_broker=1.2.3.4\n# ";
    for (int i = 0; i < 200; i++) strcat(s, "x");
    strcat(s, "\nslave=9,3,0,1\n");
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.slave_count, 1);
    CHECK_EQ(c.slaves[0].id, 9);
}

static void long_broker_truncated_and_terminated(void)
{
    DeviceConfig c;
    char s[256] = "mqtt_broker=";
    for (int i = 0; i < 80; i++) strcat(s, "a");
    strcat(s, "\nslave=1,3,0,1\n");
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(strlen(c.mqtt_broker), MQTT_BROKER_MAXLEN - 1);
}

static void invalid_port_keeps_default(void)
{
    DeviceConfig c;
    CHECK_EQ(parse("mqtt_broker=h\nmqtt_port=0\nslave=1,3,0,1\n", &c), 0);
    CHECK_EQ(c.mqtt_port, 1883);
    CHECK_EQ(parse("mqtt_broker=h\nmqtt_port=70000\nslave=1,3,0,1\n", &c), 0);
    CHECK_EQ(c.mqtt_port, 1883);
}

static void length_limits_parsing(void)
{
    /* Buffer is not NUL-terminated at len: parser must honour len only. */
    DeviceConfig c;
    const char buf[] = "mqtt_broker=1.2.3.4\nslave=1,3,0,1\nslave=2,3,0,1\n";
    uint16_t len = (uint16_t)(strstr(buf, "slave=2") - buf);
    CHECK_EQ(config_parse(buf, len, &c), 0);
    CHECK_EQ(c.slave_count, 1);
}

static void timing_and_qos_defaults(void)
{
    DeviceConfig c;
    CHECK_EQ(parse("mqtt_broker=1.2.3.4\nslave=1,3,0,1\n", &c), 0);
    CHECK_EQ(c.mqtt_qos, 1);
    CHECK_EQ(c.mqtt_retain, 1);
    CHECK_EQ(c.mqtt_log, 0);
    CHECK_STR(c.syslog_server, "");
    CHECK_EQ(c.syslog_port, 514);
    CHECK_EQ(c.syslog_off, 0);
    CHECK_EQ(c.modbus_poll_delay_ms, MODBUS_POLL_DELAY_DEFAULT_MS);
    CHECK_EQ(c.modbus_timeout_ms, MODBUS_TIMEOUT_DEFAULT_MS);
}

static void stats_interval_key(void)
{
    DeviceConfig c;
    CHECK_EQ(parse("mqtt_broker=1.2.3.4\nslave=1,3,0,1\n", &c), 0);
    CHECK_EQ(c.stats_interval_s, 60);
    CHECK_EQ(parse("mqtt_broker=1.2.3.4\nstats_interval_s=300\nslave=1,3,0,1\n", &c), 0);
    CHECK_EQ(c.stats_interval_s, 300);
    const char *bad[] = { "stats_interval_s=9\n", "stats_interval_s=3601\n", "stats_interval_s=1m\n",
                          "stats_interval_s=\n", "stats_interval_s=-60\n" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char s[128];
        snprintf(s, sizeof s, "mqtt_broker=1.2.3.4\n%sslave=1,3,0,1\n", bad[i]);
        CHECK_EQ(parse(s, &c), 0);
        CHECK_EQ(c.stats_interval_s, 60);
    }
}

static void syslog_server_key(void)
{
    DeviceConfig c;
    CHECK_EQ(parse("mqtt_broker=1.2.3.4\nsyslog_server=192.0.2.21\nslave=1,3,0,1\n", &c), 0);
    CHECK_STR(c.syslog_server, "192.0.2.21"); CHECK_EQ(c.syslog_port, 514); CHECK_EQ(c.syslog_off, 0);
    CHECK_EQ(parse("mqtt_broker=1.2.3.4\nsyslog_server = 192.168.1.5:5140\nslave=1,3,0,1\n", &c), 0);
    CHECK_STR(c.syslog_server, "192.168.1.5"); CHECK_EQ(c.syslog_port, 5140);
    CHECK_EQ(parse("mqtt_broker=1.2.3.4\nsyslog_server=off\nslave=1,3,0,1\n", &c), 0);
    CHECK_STR(c.syslog_server, ""); CHECK_EQ(c.syslog_off, 1);
    const char *bad[] = { "syslog_server=10.0.0\n", "syslog_server=10.0.0.256\n", "syslog_server=host.lan\n",
                          "syslog_server=10.0.0.1:0\n", "syslog_server=10.0.0.1:70000\n",
                          "syslog_server=10.0.0.1:\n", "syslog_server=10.0.0.1x\n", "syslog_server=1234.0.0.1\n" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char s[128];
        snprintf(s, sizeof s, "mqtt_broker=1.2.3.4\n%sslave=1,3,0,1\n", bad[i]);
        CHECK_EQ(parse(s, &c), 0);
        CHECK_STR(c.syslog_server, "");
        CHECK_EQ(c.syslog_port, 514);
        CHECK_EQ(c.syslog_off, 0);
    }
}

static void timing_and_qos_from_file(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "mqtt_qos = 0\n"
        "mqtt_retain=0\n"
        "mqtt_log=1\n"
        "modbus_poll_delay_ms=2\n"
        "modbus_timeout_ms=150\n"
        "slave=1,3,0,1\n";
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.mqtt_qos, 0);
    CHECK_EQ(c.mqtt_retain, 0);
    CHECK_EQ(c.mqtt_log, 1);
    CHECK_EQ(c.modbus_poll_delay_ms, 2);
    CHECK_EQ(c.modbus_timeout_ms, 150);
}

static void bad_timing_and_qos_keep_defaults(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "mqtt_qos=2\n"                     /* QoS 2 not supported */
        "mqtt_retain=yes\n"
        "mqtt_log=2\n"
        "modbus_poll_delay_ms=1\n"          /* below the 1.75 ms inter-frame gap */
        "modbus_timeout_ms=99999\n"
        "modbus_timeout_ms=12x\n"
        "slave=1,3,0,1\n";
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.mqtt_qos, 1);
    CHECK_EQ(c.mqtt_retain, 1);
    CHECK_EQ(c.mqtt_log, 0);
    CHECK_EQ(c.modbus_poll_delay_ms, MODBUS_POLL_DELAY_DEFAULT_MS);
    CHECK_EQ(c.modbus_timeout_ms, MODBUS_TIMEOUT_DEFAULT_MS);
}

static void slave_deadband_optional(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "slave=1,3,0,2\n"
        "slave=2,4,10,2,50\n"
        "slave=3,1,0,8,7\n"                /* coils: deadband ignored */
        "slave=4,3,0,1,70000\n"            /* out of range: line rejected */
        "slave=5,3,0,1,-1\n";
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.slave_count, 3);
    CHECK_EQ(c.slaves[0].deadband, 0);
    CHECK_EQ(c.slaves[1].deadband, 50);
    CHECK_EQ(c.slaves[2].deadband, 0);
}

static void bus_settings_defaults_and_file(void)
{
    DeviceConfig c;
    CHECK_EQ(parse("mqtt_broker=1.2.3.4\nslave=1,3,0,1\n", &c), 0);
    CHECK_EQ(c.modbus_baud, 115200);
    CHECK_EQ(c.modbus_parity, 'N');
    CHECK_EQ(c.modbus_stop_bits, 1);
    CHECK_EQ(c.modbus_poll_interval_ms, 1000);
    CHECK_EQ(c.slaves[0].interval_ms, 1000);

    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "modbus_baud=9600\n"
        "modbus_parity=even\n"
        "modbus_stop_bits=2\n"
        "slave=1,3,0,1\n";
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.modbus_baud, 9600);
    CHECK_EQ(c.modbus_parity, 'E');
    CHECK_EQ(c.modbus_stop_bits, 2);
    CHECK_EQ(parse("mqtt_broker=1.2.3.4\nmodbus_parity=O\nslave=1,3,0,1\n", &c), 0);
    CHECK_EQ(c.modbus_parity, 'O');
}

static void bad_bus_settings_keep_defaults(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "modbus_baud=9601\n"               /* not a standard rate */
        "modbus_baud=-9600\n"
        "modbus_baud=99999999999\n"
        "modbus_parity=mark\n"
        "modbus_stop_bits=1.5\n"
        "slave=1,3,0,1\n";
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.modbus_baud, 115200);
    CHECK_EQ(c.modbus_parity, 'N');
    CHECK_EQ(c.modbus_stop_bits, 1);
}

static void poll_interval_units(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "slave=1,3,0,1,,20Hz\n"           /* empty deadband, own rate */
        "slave=2,3,0,1,0,5s\n"
        "slave=3,3,0,1,10,250ms\n"
        "slave=4,3,0,1,0,750\n"
        "slave=5,3,0,1,0,2min\n"
        "slave=6,3,0,1,0,3HZ\n"            /* rounded: 333 ms */
        "slave=7,3,0,1\n"                  /* global default, set below */
        "slave=8,3,0,1,5\n"
        "modbus_poll_interval=2s\n";
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.slave_count, 8);
    CHECK_EQ(c.slaves[0].interval_ms, 50);
    CHECK_EQ(c.slaves[0].deadband, 0);
    CHECK_EQ(c.slaves[1].interval_ms, 5000);
    CHECK_EQ(c.slaves[2].interval_ms, 250);
    CHECK_EQ(c.slaves[2].deadband, 10);
    CHECK_EQ(c.slaves[3].interval_ms, 750);
    CHECK_EQ(c.slaves[4].interval_ms, 120000);
    CHECK_EQ(c.slaves[5].interval_ms, 333);
    CHECK_EQ(c.slaves[6].interval_ms, 2000);
    CHECK_EQ(c.slaves[7].interval_ms, 2000);
    CHECK_EQ(c.slaves[7].deadband, 5);
}

static void bad_intervals_rejected(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "modbus_poll_interval=200Hz\n"     /* 5 ms: faster than 100 Hz */
        "modbus_poll_interval=2h\n"
        "slave=1,3,0,1,0,5ms\n"            /* below 10 ms: line skipped */
        "slave=2,3,0,1,0,0Hz\n"
        "slave=3,3,0,1,0,fast\n"
        "slave=4,3,0,1,0,2s,extra\n"
        "slave=5,3,0,1,0,61min\n"
        "slave=6,3,0,1,0,1h\n"              /* unit not supported */
        "slave=7,3,0,1,0,100Hz\n";         /* exactly 10 ms: ok */
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.modbus_poll_interval_ms, 1000);
    CHECK_EQ(c.slave_count, 1);
    CHECK_EQ(c.slaves[0].id, 7);
    CHECK_EQ(c.slaves[0].interval_ms, 10);
}

static void slave_fields_strict(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "slave= 9 , 3 , 0 , 2 \n"          /* spaces around fields are fine */
        "slave=1,3,0\n"                    /* too few */
        "slave=1,3x,0,1\n"
        "slave=,3,0,1\n"
        "slave=1,3,0,1,-1\n";
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.slave_count, 1);
    CHECK_EQ(c.slaves[0].id, 9);
    CHECK_EQ(c.slaves[0].reg_count, 2);
}

/* ---- streaming (config_stream_*): the firmware parses TFTP blocks as they arrive ---- */

static int parse_in_pieces(const char *s, size_t piece, DeviceConfig *cfg)
{
    ConfigStream st;
    config_stream_begin(&st, cfg);
    size_t n = strlen(s);
    for (size_t off = 0; off < n; off += piece) {
        size_t k = n - off < piece ? n - off : piece;
        if (config_stream_feed(&st, s + off, (uint16_t)k) != 0) return -2;
    }
    return config_stream_end(&st);
}

/* the F2 file of 2026-12: 60 slave= lines, 1900 B, CRLF */
static void build_f2(char *s, size_t size)
{
    size_t n = (size_t)snprintf(s, size, "# F2 test\r\nmqtt_broker=192.0.2.10\r\n"
                                "mqtt_topic_prefix=modbus/F2\r\nmodbus_poll_interval=200ms\r\n");
    for (int dev = 0; dev < 7; dev++)
        for (int q = 0; q < 4; q++) {
            n += (size_t)snprintf(s + n, size - n, "slave=%d,3,%d,1\r\nslave=%d,3,%d,6,,30s,int32_swap\r\n",
                                  120 + dev, 16 * (q + 1), 120 + dev, 16 * (q + 1) + 2);
        }
    n += (size_t)snprintf(s + n, size - n, "slave=129,2,0,4\r\nslave=130,2,0,4\r\nslave=122,1,0,8\r\n"
                          "slave=123,1,0,8");                       /* no line ending at the end */
}

static void stream_any_piece_size_same_result(void)
{
    static char s[CONFIG_FILE_MAX];
    build_f2(s, sizeof s);
    DeviceConfig whole, piece;
    CHECK_EQ(parse(s, &whole), 0);
    CHECK_EQ(whole.slave_count, 60);
    CHECK_STR(whole.mqtt_topic_prefix, "modbus/F2");
    CHECK_EQ(whole.slaves[59].id, 123);
    CHECK_EQ(whole.slaves[1].value_type, MB_TYPE_INT32_SWAP);
    CHECK_EQ(whole.slaves[1].interval_ms, 30000);
    CHECK_EQ(whole.slaves[0].interval_ms, 200);
    const size_t pieces[] = { 1, 2, 3, 7, 64, 127, 128, 129, 512, 4096 };
    for (size_t i = 0; i < sizeof pieces / sizeof pieces[0]; i++) {
        memset(&piece, 0xA5, sizeof piece);
        CHECK_EQ(parse_in_pieces(s, pieces[i], &piece), 0);
        CHECK(memcmp(&whole, &piece, sizeof whole) == 0);
    }
}

/* CRLF split between two TFTP blocks: one line ending, not an empty line */
static void stream_crlf_split_across_pieces(void)
{
    DeviceConfig c;
    ConfigStream st;
    config_stream_begin(&st, &c);
    CHECK_EQ(config_stream_feed(&st, "mqtt_broker=1.2.3.4\r", 20), 0);
    CHECK_EQ(config_stream_feed(&st, "\nslave=5,3,", 11), 0);
    CHECK_EQ(config_stream_feed(&st, "7,2\r\n", 5), 0);
    CHECK_EQ(config_stream_end(&st), 0);
    CHECK_STR(c.mqtt_broker, "1.2.3.4");
    CHECK_EQ(c.slave_count, 1);
    CHECK_EQ(c.slaves[0].start_reg, 7);
    CHECK_EQ(c.slaves[0].reg_count, 2);
}

/* an overlong line split over pieces is skipped as a whole, the next line counts */
static void stream_overlong_line_skipped(void)
{
    static char s[600];
    int n = snprintf(s, sizeof s, "mqtt_broker=1.2.3.4\nslave=1,3,0,1 #");
    memset(s + n, 'x', 300);
    snprintf(s + n + 300, sizeof s - (size_t)n - 300, "\nslave=2,3,0,1\n");
    DeviceConfig c;
    CHECK_EQ(parse_in_pieces(s, 50, &c), 0);
    CHECK_EQ(c.slave_count, 1);
    CHECK_EQ(c.slaves[0].id, 2);
    /* and as the very last line, without a line ending */
    s[n + 300] = '\0';
    CHECK_EQ(parse_in_pieces(s, 50, &c), -1);       /* no slave left */
}

/* larger than CONFIG_FILE_MAX: refused, not cut short */
static void stream_file_too_large_refused(void)
{
    static char s[CONFIG_FILE_MAX + 64];
    int n = snprintf(s, sizeof s, "mqtt_broker=1.2.3.4\nslave=1,3,0,1\n");
    memset(s + n, '#', sizeof s - (size_t)n - 1);
    s[sizeof s - 1] = '\0';
    DeviceConfig c;
    CHECK_EQ(parse_in_pieces(s, 512, &c), -2);
    ConfigStream st;
    config_stream_begin(&st, &c);
    (void)config_stream_feed(&st, s, CONFIG_FILE_MAX);
    CHECK_EQ(config_stream_feed(&st, "\n", 1), -1);
    CHECK(st.too_large);
    CHECK_EQ(config_stream_end(&st), -1);
    /* exactly CONFIG_FILE_MAX is fine */
    s[CONFIG_FILE_MAX - 1] = '\n';
    s[CONFIG_FILE_MAX] = '\0';
    CHECK_EQ(parse_in_pieces(s, 512, &c), 0);
}

/* a retry starts from the defaults: nothing of a broken first attempt is left */
static void stream_begin_resets(void)
{
    DeviceConfig c;
    ConfigStream st;
    config_stream_begin(&st, &c);
    CHECK_EQ(config_stream_feed(&st, "mqtt_port=1999\nslave=1,3,0,1\nslave=2,3,", 37), 0);
    config_stream_begin(&st, &c);                 /* transfer timed out, try again */
    CHECK_EQ(config_stream_feed(&st, "mqtt_broker=1.2.3.4\nslave=9,3,0,1\n", 34), 0);
    CHECK_EQ(config_stream_end(&st), 0);
    CHECK_EQ(c.mqtt_port, 1883);
    CHECK_EQ(c.slave_count, 1);
    CHECK_EQ(c.slaves[0].id, 9);
}

/* parse one slave= line; its restore mask, or -1 if the line was refused */
static long long mask_of(const char *line)
{
    char buf[200];
    DeviceConfig c;
    snprintf(buf, sizeof buf, "mqtt_broker=1.2.3.4\nslave=1,4,0,1\nslave=%s\n", line);
    if (config_parse(buf, (uint16_t)strlen(buf), &c) != 0) return -2;
    return c.slave_count == 2 ? (long long)c.slaves[1].restore_mask : -1;
}

static void restore_mode(void)
{
    CHECK_EQ(mask_of("102,1,816,8"), 0);
    CHECK_EQ(mask_of("102,1,816,8,,2s,,"), 0);
    CHECK_EQ(mask_of("102,1,816,8,,2s,,report"), 0);
    CHECK_EQ(mask_of("102,1,816,8,,2s,,restore"), 0xFF);
    CHECK_EQ(mask_of("102,1,816,8,,2s,, Restore "), 0xFF);
    CHECK_EQ(mask_of("102,1,816,8,,2s,,restore:0f"), 0x0F);
    CHECK_EQ(mask_of("102,1,816,8,,2s,,RESTORE:A0"), 0xA0);
    CHECK_EQ(mask_of("102,1,816,32,,,,restore"), 0xFFFFFFFFLL);
    CHECK_EQ(mask_of("102,1,816,32,,,,restore:80000001"), 0x80000001LL);
    CHECK_EQ(mask_of("120,3,16,1,,2s,,restore"), 1);
    CHECK_EQ(mask_of("120,3,16,4,,2s,int16,restore"), 0x0F);
    /* the other modes stay possible everywhere */
    CHECK_EQ(mask_of("120,4,16,40,,2s,int32,report"), 0);
}

static void bad_restore_modes_rejected(void)
{
    CHECK_EQ(mask_of("102,2,0,8,,,,restore"), -1);          /* inputs cannot be written */
    CHECK_EQ(mask_of("102,4,0,8,,,,restore"), -1);
    CHECK_EQ(mask_of("102,3,0,8,,,int32,restore"), -1);     /* halves of a 32-bit value */
    CHECK_EQ(mask_of("102,3,0,33,,,,restore"), -1);
    CHECK_EQ(mask_of("102,1,816,8,,,,restore:"), -1);
    CHECK_EQ(mask_of("102,1,816,8,,,,restore:0"), -1);
    CHECK_EQ(mask_of("102,1,816,8,,,,restore:100"), -1);    /* bit 8 of 8 values */
    CHECK_EQ(mask_of("102,1,816,8,,,,restore:0x1"), -1);
    CHECK_EQ(mask_of("102,1,816,8,,,,restore:000000001"), -1);
    CHECK_EQ(mask_of("102,1,816,8,,,,restor"), -1);
    CHECK_EQ(mask_of("102,1,816,8,,,,restored"), -1);
    CHECK_EQ(mask_of("102,1,816,8,,,,restore,1"), -1);      /* nine fields */
}

static void restore_delay_key(void)
{
    DeviceConfig c;
    const char *const f = "mqtt_broker=1.2.3.4\nslave=1,3,0,1\n%s";
    static const struct { const char *line; unsigned ms; } t[] = {
        {"", 250}, {"modbus_restore_delay_ms=50\n", 50}, {"modbus_restore_delay_ms=10000\n", 10000},
        {"modbus_restore_delay_ms=49\n", 250}, {"modbus_restore_delay_ms=10001\n", 250},
        {"modbus_restore_delay_ms=x\n", 250},
    };
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        char buf[200];
        snprintf(buf, sizeof buf, f, t[i].line);
        CHECK_EQ(config_parse(buf, (uint16_t)strlen(buf), &c), 0);
        CHECK_EQ(c.modbus_restore_delay_ms, t[i].ms);
        CHECK_EQ(c.modbus_timeout_ms, MODBUS_TIMEOUT_DEFAULT_MS);
        CHECK_EQ(c.modbus_poll_delay_ms, MODBUS_POLL_DELAY_DEFAULT_MS);
    }
}

int main(void)
{
    RUN(full_config_lf);
    RUN(crlf_spaces_comments_no_trailing_newline);
    RUN(missing_broker_fails);
    RUN(missing_slaves_fails);
    RUN(invalid_slave_id_and_count_rejected);
    RUN(write_or_unknown_function_rejected);
    RUN(start_register_out_of_range_rejected);
    RUN(slave_list_full_accepted);
    RUN(too_many_slave_lines_refused);
    RUN(value_types);
    RUN(bad_value_types_rejected);
    RUN(overlong_line_skipped_not_split);
    RUN(long_broker_truncated_and_terminated);
    RUN(invalid_port_keeps_default);
    RUN(length_limits_parsing);
    RUN(timing_and_qos_defaults);
    RUN(timing_and_qos_from_file);
    RUN(syslog_server_key);
    RUN(stats_interval_key);
    RUN(bad_timing_and_qos_keep_defaults);
    RUN(slave_deadband_optional);
    RUN(bus_settings_defaults_and_file);
    RUN(bad_bus_settings_keep_defaults);
    RUN(poll_interval_units);
    RUN(bad_intervals_rejected);
    RUN(slave_fields_strict);
    RUN(stream_any_piece_size_same_result);
    RUN(stream_crlf_split_across_pieces);
    RUN(stream_overlong_line_skipped);
    RUN(stream_file_too_large_refused);
    RUN(stream_begin_resets);
    RUN(long_bit_lines_accepted);
    RUN(float32_types_and_decimal_deadband);
    RUN(long_register_lines_accepted);
    RUN(register_pool_limit);
    RUN(restore_mode);
    RUN(bad_restore_modes_rejected);
    RUN(restore_delay_key);
    TEST_MAIN_END();
}
