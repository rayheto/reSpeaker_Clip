# Host unit tests for the S1 pure-C WiFi STA security/policy modules.
#
# Build with host gcc + ASan/UBSan:
#   make -C tests/wifi_sta_host clean test
#
# Sources are the exact firmware files under applications/clip/src so the
# host tests exercise the same parser/validator/redactor/policy code
# compiled into the device firmware.

CC ?= gcc
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
          -fno-omit-frame-pointer -g -O1
INCLUDES := -I../../applications/clip/include
SRCS := ../../applications/clip/src/wifi_sta_cfg.c \
        ../../applications/clip/src/at_log.c
POLICY_SRCS := ../../applications/clip/src/wifi_sta_policy.c
M2_SRCS := ../../applications/clip/src/wifi_sta_cfg.c \
           ../../applications/clip/src/at_cmd_policy.c \
           ../../applications/clip/src/wifi_udp_auth.c \
           ../../applications/clip/src/wifi_sta_policy.c \
           ../../applications/clip/src/at_log.c
ATS_SRCS := ../../applications/clip/src/at_cmd_policy.c \
            ../../applications/clip/src/wifi_udp_auth.c \
            ../../applications/clip/src/at_log.c \
            ../../applications/clip/src/wifi_sta_cfg.c
BUILD_DIR ?= build
BIN := $(BUILD_DIR)/test_wifi_sta
POLICY_BIN := $(BUILD_DIR)/test_wifi_sta_policy
CONC_BIN := $(BUILD_DIR)/test_clip_concurrency
M2_BIN := $(BUILD_DIR)/test_wifi_m2
ATS_BIN := $(BUILD_DIR)/test_at_server_host
M3_BIN := $(BUILD_DIR)/test_sta_m3
FIX1_BIN := $(BUILD_DIR)/test_fix1
FIX2_BIN := $(BUILD_DIR)/test_fix2
FIX3_BIN := $(BUILD_DIR)/test_fix3
FIX4_BIN := $(BUILD_DIR)/test_fix4
FIX5_BIN := $(BUILD_DIR)/test_fix5

.PHONY: all test static-check clean

all: $(BIN) $(POLICY_BIN) $(CONC_BIN) $(M2_BIN) $(ATS_BIN) $(M3_BIN) $(FIX1_BIN) $(FIX2_BIN) $(FIX3_BIN) $(FIX4_BIN) $(FIX5_BIN)

$(BIN): test_wifi_sta.c $(SRCS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ test_wifi_sta.c $(SRCS)

$(POLICY_BIN): test_wifi_sta_policy.c $(POLICY_SRCS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -pthread -o $@ test_wifi_sta_policy.c $(POLICY_SRCS)

$(CONC_BIN): test_clip_concurrency.c ../../applications/clip/include/clip_concurrency.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -pthread -o $@ test_clip_concurrency.c

$(M2_BIN): test_wifi_m2.c $(M2_SRCS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ test_wifi_m2.c $(M2_SRCS)

$(ATS_BIN): test_at_server_host.c $(ATS_SRCS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ test_at_server_host.c $(ATS_SRCS)

$(M3_BIN): test_sta_m3.c ../../applications/clip/include/battery_wifi_load.h \
           ../../applications/clip/include/ota_wifi_policy.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ test_sta_m3.c

$(FIX1_BIN): test_fix1.c ../../applications/clip/src/config_store_policy.c \
            ../../applications/clip/src/wifi_sta_policy.c \
            ../../applications/clip/src/reset_txn_policy.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ test_fix1.c \
	    ../../applications/clip/src/config_store_policy.c \
	    ../../applications/clip/src/wifi_sta_policy.c \
	    ../../applications/clip/src/reset_txn_policy.c

$(FIX2_BIN): test_fix2.c ../../applications/clip/src/reset_txn_policy.c \
            ../../applications/clip/src/config_store_policy.c \
            ../../applications/clip/src/wifi_sta_policy.c \
            ../../applications/clip/src/wifi_udp_auth.c \
            ../../applications/clip/src/at_cmd_policy.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ test_fix2.c \
	    ../../applications/clip/src/reset_txn_policy.c \
	    ../../applications/clip/src/config_store_policy.c \
	    ../../applications/clip/src/wifi_sta_policy.c \
	    ../../applications/clip/src/wifi_udp_auth.c \
	    ../../applications/clip/src/at_cmd_policy.c

$(FIX3_BIN): test_fix3.c ../../applications/clip/src/reset_txn_policy.c \
            ../../applications/clip/src/config_store_policy.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ test_fix3.c \
	    ../../applications/clip/src/reset_txn_policy.c \
	    ../../applications/clip/src/config_store_policy.c

$(FIX4_BIN): test_fix4.c ../../applications/clip/src/reset_txn_policy.c \
            ../../applications/clip/src/config_store_policy.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ test_fix4.c \
	    ../../applications/clip/src/reset_txn_policy.c \
	    ../../applications/clip/src/config_store_policy.c

$(FIX5_BIN): test_fix5.c ../../applications/clip/src/reset_txn_policy.c \
            ../../applications/clip/src/config_store_policy.c \
            ../../applications/clip/src/storage_probe_policy.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ test_fix5.c \
	    ../../applications/clip/src/reset_txn_policy.c \
	    ../../applications/clip/src/config_store_policy.c \
	    ../../applications/clip/src/storage_probe_policy.c

$(BUILD_DIR):
	mkdir -p $@

static-check:
	python3 check_static.py

test: $(BIN) $(POLICY_BIN) $(CONC_BIN) $(M2_BIN) $(ATS_BIN) $(M3_BIN) $(FIX1_BIN) $(FIX2_BIN) $(FIX3_BIN) $(FIX4_BIN) $(FIX5_BIN) static-check
	$(BIN)
	$(POLICY_BIN)
	$(CONC_BIN)
	$(M2_BIN)
	$(ATS_BIN)
	$(M3_BIN)
	$(FIX1_BIN)
	$(FIX2_BIN)
	$(FIX3_BIN)
	$(FIX4_BIN)
	$(FIX5_BIN)

clean:
	rm -rf $(BUILD_DIR)