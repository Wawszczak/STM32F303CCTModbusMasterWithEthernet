/*
 * Host tests for Core/Src/mb_write.c (MQTT command -> Modbus write).
 */
#include "test.h"
#include "mb_write.h"

static DeviceConfig cfg(void)
{
    DeviceConfig c;
    memset(&c, 0, sizeof c);
    strcpy(c.mqtt_topic_prefix, "modbus/0219002a0001");
    c.slaves[0] = (ModbusSlaveConfig){ .id = 110, .function = 3, .start_reg = 16, .reg_count = 4 };
    c.slaves[1] = (ModbusSlaveConfig){ .id = 20,  .function = 1, .start_reg = 0,  .reg_count = 4 };
    c.slaves[2] = (ModbusSlaveConfig){ .id = 20,  .function = 3, .start_reg = 100, .reg_count = 2 };
    c.slaves[3] = (ModbusSlaveConfig){ .id = 30,  .function = 4, .start_reg = 0,  .reg_count = 2 };
    /* MR-RO-4 style: relay state 16 (16-bit) and counters 18..23 (int32_swap) */
    c.slaves[4] = (ModbusSlaveConfig){ .id = 101, .function = 3, .start_reg = 16, .reg_count = 1 };
    c.slaves[5] = (ModbusSlaveConfig){ .id = 101, .function = 3, .start_reg = 18, .reg_count = 6,
                                       .value_type = MB_TYPE_INT32_SWAP };
    /* same register read by a 32-bit and a 16-bit line: the 16-bit one wins */
    c.slaves[6] = (ModbusSlaveConfig){ .id = 102, .function = 3, .start_reg = 0, .reg_count = 2,
                                       .value_type = MB_TYPE_UINT32 };
    c.slaves[7] = (ModbusSlaveConfig){ .id = 102, .function = 3, .start_reg = 1, .reg_count = 1,
                                       .value_type = MB_TYPE_INT16 };
    c.slave_count = 8;
    return c;
}

static MbwResult topic(const char *t, MbWrite *w)
{
    DeviceConfig c = cfg();
    memset(w, 0xAA, sizeof *w);
    return mbw_parse_topic(&c, t, w);
}

static void holding_topic_maps_to_fc6_and_line(void)
{
    MbWrite w;
    CHECK_EQ(topic("modbus/0219002a0001/110/holding/18/set", &w), MBW_OK);
    CHECK_EQ(w.line, 0); CHECK_EQ(w.reg, 2); CHECK_EQ(w.id, 110);
    CHECK_EQ(w.function, 6); CHECK_EQ(w.address, 18);
    CHECK_EQ(topic("modbus/0219002a0001/20/holding/101/set", &w), MBW_OK);
    CHECK_EQ(w.line, 2); CHECK_EQ(w.reg, 1);
}

static void coil_topic_maps_to_fc5(void)
{
    MbWrite w;
    CHECK_EQ(topic("modbus/0219002a0001/20/coil/3/set", &w), MBW_OK);
    CHECK_EQ(w.line, 1); CHECK_EQ(w.reg, 3); CHECK_EQ(w.function, 5); CHECK_EQ(w.address, 3);
}

static void only_configured_registers(void)
{
    MbWrite w;
    CHECK_EQ(topic("modbus/0219002a0001/110/holding/20/set", &w), MBW_NOT_CONFIGURED);  /* past the end */
    CHECK_EQ(topic("modbus/0219002a0001/110/holding/15/set", &w), MBW_NOT_CONFIGURED);  /* before start */
    CHECK_EQ(topic("modbus/0219002a0001/111/holding/16/set", &w), MBW_NOT_CONFIGURED);  /* other slave */
    CHECK_EQ(topic("modbus/0219002a0001/110/coil/16/set", &w), MBW_NOT_CONFIGURED);     /* other table */
    CHECK_EQ(topic("modbus/0219002a0001/30/input/0/set", &w), MBW_READ_ONLY);
    CHECK_EQ(topic("modbus/0219002a0001/30/discrete/0/set", &w), MBW_READ_ONLY);
}

static void malformed_topics_rejected(void)
{
    MbWrite w;
    CHECK_EQ(topic("modbus/0219002a0001/110/holding/16", &w), MBW_NOT_SET);   /* our own value topic */
    CHECK_EQ(topic("modbus/0219002a0001/status", &w), MBW_NOT_SET);
    CHECK_EQ(topic("modbus/other/110/holding/16/set", &w), MBW_BAD_TOPIC);
    CHECK_EQ(topic("modbus/0219002a0001x/110/holding/16/set", &w), MBW_BAD_TOPIC);
    CHECK_EQ(topic("modbus/0219002a0001/0/holding/16/set", &w), MBW_BAD_TOPIC);
    CHECK_EQ(topic("modbus/0219002a0001/248/holding/16/set", &w), MBW_BAD_TOPIC);
    CHECK_EQ(topic("modbus/0219002a0001/x/holding/16/set", &w), MBW_BAD_TOPIC);
    CHECK_EQ(topic("modbus/0219002a0001/110/register/16/set", &w), MBW_BAD_TOPIC);
    CHECK_EQ(topic("modbus/0219002a0001/110/holding/16x/set", &w), MBW_BAD_TOPIC);
    CHECK_EQ(topic("modbus/0219002a0001/110/holding//set", &w), MBW_BAD_TOPIC);
    CHECK_EQ(topic("modbus/0219002a0001/110/holding/70000/set", &w), MBW_BAD_TOPIC);
    CHECK_EQ(topic("modbus/0219002a0001/110/holding/16/extra/set", &w), MBW_BAD_TOPIC);
    CHECK_EQ(topic("/set", &w), MBW_BAD_TOPIC);
}

static MbwResult val(uint8_t fc, const char *p, uint16_t *out)
{
    MbWrite w = { .function = fc };
    MbwResult r = mbw_parse_value(p, (uint16_t)strlen(p), &w);
    *out = w.value;
    return r;
}

static void register_values(void)
{
    uint16_t v;
    CHECK_EQ(val(6, "0", &v), MBW_OK);      CHECK_EQ(v, 0);
    CHECK_EQ(val(6, "65535", &v), MBW_OK);  CHECK_EQ(v, 65535);
    CHECK_EQ(val(6, "-1", &v), MBW_OK);     CHECK_EQ(v, 0xFFFF);
    CHECK_EQ(val(6, "-32768", &v), MBW_OK); CHECK_EQ(v, 0x8000);
    CHECK_EQ(val(6, "12.0", &v), MBW_OK);   CHECK_EQ(v, 12);
    CHECK_EQ(val(6, " 7\r\n", &v), MBW_OK); CHECK_EQ(v, 7);
    CHECK_EQ(val(6, "ON", &v), MBW_OK);     CHECK_EQ(v, 1);
    CHECK_EQ(val(6, "off", &v), MBW_OK);    CHECK_EQ(v, 0);
    CHECK_EQ(val(6, "65536", &v), MBW_BAD_VALUE);
    CHECK_EQ(val(6, "-32769", &v), MBW_BAD_VALUE);
    CHECK_EQ(val(6, "12.5", &v), MBW_BAD_VALUE);
    CHECK_EQ(val(6, "1e3", &v), MBW_BAD_VALUE);
    CHECK_EQ(val(6, "", &v), MBW_BAD_VALUE);
    CHECK_EQ(val(6, "-", &v), MBW_BAD_VALUE);
    CHECK_EQ(val(6, "99999999999", &v), MBW_BAD_VALUE);
}

static void coil_values(void)
{
    uint16_t v;
    CHECK_EQ(val(5, "1", &v), MBW_OK);      CHECK_EQ(v, 0xFF00);
    CHECK_EQ(val(5, "0", &v), MBW_OK);      CHECK_EQ(v, 0x0000);
    CHECK_EQ(val(5, "ON", &v), MBW_OK);     CHECK_EQ(v, 0xFF00);
    CHECK_EQ(val(5, "true", &v), MBW_OK);   CHECK_EQ(v, 0xFF00);
    CHECK_EQ(val(5, "OFF", &v), MBW_OK);    CHECK_EQ(v, 0x0000);
    CHECK_EQ(val(5, "CLOSED", &v), MBW_OK); CHECK_EQ(v, 0x0000);
    CHECK_EQ(val(5, "2", &v), MBW_BAD_VALUE);
    CHECK_EQ(val(5, "-1", &v), MBW_BAD_VALUE);
    CHECK_EQ(val(5, "TOGGLE", &v), MBW_BAD_VALUE);
}

static void values_of_32bit_lines_are_not_writable(void)
{
    MbWrite w;
    CHECK_EQ(topic("modbus/0219002a0001/101/holding/16/set", &w), MBW_OK);   /* relay */
    CHECK_EQ(w.line, 4); CHECK_EQ(w.reg, 0);
    CHECK_EQ(topic("modbus/0219002a0001/101/holding/18/set", &w), MBW_WIDE);
    CHECK_EQ(topic("modbus/0219002a0001/101/holding/19/set", &w), MBW_WIDE);
    CHECK_EQ(topic("modbus/0219002a0001/101/holding/17/set", &w), MBW_NOT_CONFIGURED);
    CHECK_EQ(topic("modbus/0219002a0001/102/holding/1/set", &w), MBW_OK);
    CHECK_EQ(w.line, 7); CHECK_EQ(w.reg, 0);
    CHECK_EQ(topic("modbus/0219002a0001/102/holding/0/set", &w), MBW_WIDE);
}

int main(void)
{
    RUN(holding_topic_maps_to_fc6_and_line);
    RUN(coil_topic_maps_to_fc5);
    RUN(only_configured_registers);
    RUN(malformed_topics_rejected);
    RUN(register_values);
    RUN(coil_values);
    RUN(values_of_32bit_lines_are_not_writable);
    TEST_MAIN_END();
}
