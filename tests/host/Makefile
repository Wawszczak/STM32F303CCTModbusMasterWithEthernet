# Host-side unit tests (Linux/WSL gcc). Run from Windows: tools\test.ps1
# Binaries run under "setarch -R" (no ASLR): gcc-9 ASan otherwise spins in an
# endless "AddressSanitizer:DEADLYSIGNAL" loop on current WSL kernels.
SRC  := ../../ModbusMasterWithEthernet/Core/Src
INC  := ../../ModbusMasterWithEthernet/Core/Inc
OUT  := build
CC   ?= gcc
# stubs/ first so the HAL/RTOS/lwIP stand-ins win over vendor headers
CFLAGS := -std=gnu11 -g -O1 -Wall -Wextra -Wno-unused-parameter \
          -fsanitize=address,undefined -fno-omit-frame-pointer \
          -Istubs -I. -I$(INC)

TESTS := test_config_parser test_modbus test_dhcp_options test_ksz8851

all: run

$(OUT):
	mkdir -p $(OUT)

$(OUT)/test_config_parser: test_config_parser.c $(SRC)/config_parser.c test.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_config_parser.c $(SRC)/config_parser.c
$(OUT)/test_modbus: test_modbus.c $(SRC)/Modbus.c test.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_modbus.c $(SRC)/Modbus.c
$(OUT)/test_dhcp_options: test_dhcp_options.c $(SRC)/dhcp_options.c test.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_dhcp_options.c $(SRC)/dhcp_options.c
$(OUT)/test_ksz8851: test_ksz8851.c ksz_mock.c ksz_mock.h $(SRC)/ksz8851.c $(INC)/ksz8851.h test.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ test_ksz8851.c ksz_mock.c $(SRC)/ksz8851.c

run: $(addprefix $(OUT)/,$(TESTS))
	@rc=0; for t in $^; do echo "### $$t"; \
	  timeout 60 setarch $$(uname -m) -R $$t > $$t.log 2>&1; r=$$?; \
	  [ $$r -eq 124 ] && echo "FAIL $$t: whole binary timed out (60 s)"; \
	  grep -E '^(PASS|FAIL|==|    )' $$t.log; \
	  [ $$r -ne 0 ] && rc=1; done; \
	  echo; [ $$rc -eq 0 ] && echo "ALL HOST TESTS PASSED" || echo "HOST TESTS FAILED (full logs: $(OUT)/*.log)"; exit $$rc

clean:
	rm -rf $(OUT)

.PHONY: all run clean
