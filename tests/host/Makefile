# Host-side tests (Linux/WSL gcc). Run from Windows: tools\test.ps1
# Binaries run through run.sh: no ASLR (setarch -R) and a time limit. With ASLR
# gcc-9 ASan hangs in its own start-up about one run in four on WSL2. To run a
# single test: make one T=test_telemetry (or ./run.sh build/test_telemetry).
SRC  := ../../ModbusMasterWithEthernet/Core/Src
INC  := ../../ModbusMasterWithEthernet/Core/Inc
LWIP := ../../ModbusMasterWithEthernet/Middlewares/Third_Party/LwIP/src
OUT  := build
CC   ?= gcc
SAN  := -fsanitize=address,undefined -fno-omit-frame-pointer
# stubs/ first so the HAL/RTOS stand-ins win over vendor headers
CFLAGS := -std=gnu11 -g -O1 -Wall -Wextra -Wno-unused-parameter $(SAN) -Istubs -I. -I$(INC)

# timing simulation: real lwIP (project lwipopts.h, NO_SYS=1) + real driver
LWIP_SRC := $(addprefix $(LWIP)/core/, init.c def.c inet_chksum.c ip.c mem.c memp.c netif.c \
              pbuf.c raw.c stats.c sys.c timeouts.c udp.c tcp.c tcp_in.c tcp_out.c) \
            $(addprefix $(LWIP)/core/ipv4/, dhcp.c etharp.c icmp.c ip4.c ip4_addr.c ip4_frag.c) \
            $(LWIP)/netif/ethernet.c
NETSIM_CFLAGS := -std=gnu11 -g -O1 -Wall -Wno-unused-parameter -Wno-address $(SAN) -DT_TIMEOUT_S=120 \
                 -Inetsim -Istubs -I. -I$(LWIP)/include -I$(INC)

TESTS := test_config_parser test_poll_sched test_mb_write test_modbus test_dhcp_options test_ksz8851 test_telemetry test_diag test_logbuf test_netlog test_fw_image test_status_led test_mb_rx test_restore test_mbtask test_crash test_mac_uid netsim

all: run

$(OUT):
	mkdir -p $(OUT)

$(OUT)/test_config_parser: test_config_parser.c $(SRC)/config_parser.c test.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_config_parser.c $(SRC)/config_parser.c
$(OUT)/test_poll_sched: test_poll_sched.c $(SRC)/poll_sched.c $(INC)/poll_sched.h test.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_poll_sched.c $(SRC)/poll_sched.c
$(OUT)/test_mb_write: test_mb_write.c $(SRC)/mb_write.c $(INC)/mb_write.h test.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_mb_write.c $(SRC)/mb_write.c
$(OUT)/test_modbus: test_modbus.c $(SRC)/Modbus.c test.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_modbus.c $(SRC)/Modbus.c
$(OUT)/test_dhcp_options: test_dhcp_options.c $(SRC)/dhcp_options.c test.h | $(OUT)
	$(CC) $(CFLAGS) -Istubs/lwipstub -o $@ test_dhcp_options.c $(SRC)/dhcp_options.c
$(OUT)/test_ksz8851: test_ksz8851.c ksz_mock.c ksz_mock.h $(SRC)/ksz8851.c $(INC)/ksz8851.h test.h | $(OUT)
	$(CC) $(CFLAGS) -Istubs/lwipstub -o $@ test_ksz8851.c ksz_mock.c $(SRC)/ksz8851.c
$(OUT)/test_telemetry: test_telemetry.c $(SRC)/telemetry.c $(INC)/telemetry.h test.h | $(OUT)
	$(CC) $(CFLAGS) '-DTELEM_LOCK()=' '-DTELEM_UNLOCK()=' -o $@ test_telemetry.c $(SRC)/telemetry.c
$(OUT)/test_diag: test_diag.c $(SRC)/diag.c $(INC)/diag.h test.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_diag.c $(SRC)/diag.c
$(OUT)/test_logbuf: test_logbuf.c $(SRC)/logbuf.c $(INC)/logbuf.h test.h | $(OUT)
	$(CC) $(CFLAGS) '-DLOGBUF_LOCK()=' '-DLOGBUF_UNLOCK()=' -o $@ test_logbuf.c $(SRC)/logbuf.c
$(OUT)/test_netlog: test_netlog.c $(SRC)/netlog.c $(INC)/netlog.h test.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_netlog.c $(SRC)/netlog.c
$(OUT)/test_fw_image: test_fw_image.c $(SRC)/fw_image.c $(INC)/fw_image.h test.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_fw_image.c $(SRC)/fw_image.c
$(OUT)/test_mb_rx: test_mb_rx.c $(INC)/mb_rx.h test.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_mb_rx.c

$(OUT)/test_restore: test_restore.c $(SRC)/restore.c $(INC)/restore.h test.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_restore.c $(SRC)/restore.c
# the whole Modbus task on a simulated bus; mbtask/ first: its own HAL and RTOS stand-ins
MBTASK := $(addprefix $(SRC)/, ModbusTask.c Modbus.c restore.c poll_sched.c telemetry.c mb_write.c config_parser.c diag.c)
$(OUT)/test_mbtask: test_mbtask.c $(MBTASK) $(wildcard mbtask/*.h $(INC)/*.h) test.h | $(OUT)
	$(CC) -Imbtask $(CFLAGS) '-DTELEM_LOCK()=' '-DTELEM_UNLOCK()=' -o $@ test_mbtask.c $(MBTASK)
$(OUT)/test_status_led: test_status_led.c $(INC)/status_led.h test.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_status_led.c
$(OUT)/test_mac_uid: test_mac_uid.c $(INC)/mac_uid.h $(SRC)/fw_image.c test.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_mac_uid.c $(SRC)/fw_image.c
$(OUT)/test_crash: test_crash.c $(SRC)/crash.c $(INC)/crash.h test.h | $(OUT)
	$(CC) $(CFLAGS) -DCRASH_HOST_TEST -o $@ test_crash.c $(SRC)/crash.c
$(OUT)/netsim: netsim.c ksz_mock.c ksz_mock.h netsim/lwipopts.h $(SRC)/ksz8851.c $(SRC)/dhcp_options.c $(INC)/lwipopts.h test.h | $(OUT)
	$(CC) $(NETSIM_CFLAGS) -o $@ netsim.c ksz_mock.c $(SRC)/ksz8851.c $(SRC)/dhcp_options.c $(LWIP_SRC) -lm

run: $(addprefix $(OUT)/,$(TESTS))
	@rc=0; for t in $^; do echo "### $$t"; \
	  sh run.sh $$t > $$t.log 2>&1; r=$$?; \
	  [ $$r -eq 124 ] && echo "FAIL $$t: whole binary timed out (600 s)"; \
	  grep -E '^(PASS|FAIL|==|    )' $$t.log; \
	  [ $$r -ne 0 ] && rc=1; done; \
	  echo; [ $$rc -eq 0 ] && echo "ALL HOST TESTS PASSED" || echo "HOST TESTS FAILED (full logs: $(OUT)/*.log)"; exit $$rc

# only the timing simulation
netsim: $(OUT)/netsim
	@sh run.sh $(OUT)/netsim | grep -E '^(PASS|FAIL|==|    )'

# one test, e.g. make one T=test_telemetry
one: $(OUT)/$(T)
	@sh run.sh $(OUT)/$(T)

clean:
	rm -rf $(OUT)

.PHONY: all run netsim one clean
