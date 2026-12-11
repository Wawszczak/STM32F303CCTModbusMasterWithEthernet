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
        "slave=1,3,0,9\n"       /* count > MODBUS_MAX_REGS */
        "slave=1,3,0\n"         /* too few fields */
        "slave=5,3,0,2\n";      /* the only valid one */
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.slave_count, 1);
    CHECK_EQ(c.slaves[0].id, 5);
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

static void slave_list_capped(void)
{
    DeviceConfig c;
    char s[1024] = "mqtt_broker=1.2.3.4\n";
    for (int i = 1; i <= MODBUS_MAX_SLAVES + 4; i++) {
        char line[32];
        snprintf(line, sizeof line, "slave=%d,3,0,1\n", i);
        strcat(s, line);
    }
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.slave_count, MODBUS_MAX_SLAVES);
    CHECK_EQ(c.slaves[MODBUS_MAX_SLAVES - 1].id, MODBUS_MAX_SLAVES);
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
    CHECK_EQ(c.modbus_poll_delay_ms, MODBUS_POLL_DELAY_DEFAULT_MS);
    CHECK_EQ(c.modbus_timeout_ms, MODBUS_TIMEOUT_DEFAULT_MS);
}

static void timing_and_qos_from_file(void)
{
    DeviceConfig c;
    const char *s =
        "mqtt_broker=1.2.3.4\n"
        "mqtt_qos = 0\n"
        "mqtt_retain=0\n"
        "modbus_poll_delay_ms=2\n"
        "modbus_timeout_ms=150\n"
        "slave=1,3,0,1\n";
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.mqtt_qos, 0);
    CHECK_EQ(c.mqtt_retain, 0);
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
        "modbus_poll_delay_ms=1\n"          /* below the 1.75 ms inter-frame gap */
        "modbus_timeout_ms=99999\n"
        "modbus_timeout_ms=12x\n"
        "slave=1,3,0,1\n";
    CHECK_EQ(parse(s, &c), 0);
    CHECK_EQ(c.mqtt_qos, 1);
    CHECK_EQ(c.mqtt_retain, 1);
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

int main(void)
{
    RUN(full_config_lf);
    RUN(crlf_spaces_comments_no_trailing_newline);
    RUN(missing_broker_fails);
    RUN(missing_slaves_fails);
    RUN(invalid_slave_id_and_count_rejected);
    RUN(write_or_unknown_function_rejected);
    RUN(start_register_out_of_range_rejected);
    RUN(slave_list_capped);
    RUN(long_broker_truncated_and_terminated);
    RUN(invalid_port_keeps_default);
    RUN(length_limits_parsing);
    RUN(timing_and_qos_defaults);
    RUN(timing_and_qos_from_file);
    RUN(bad_timing_and_qos_keep_defaults);
    RUN(slave_deadband_optional);
    TEST_MAIN_END();
}
