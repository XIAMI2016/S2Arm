# 回写明细行的打印规则：慢回写按 10 秒时间窗汇总、破纪录才单打（#3028，graphics/nvn/gfx/nvn/nvn_land_log.h）
NATIVE_TEST_OWN += land_log
.PHONY: native-test-land_log
native-test-land_log:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -std=c11 -Wall -Wextra -Werror -o $(BUILD)/tests/t_land_log graphics/nvn/tests/t_land_log.c
	timeout 30 $(BUILD)/tests/t_land_log
TEST_TARGETS += native-test-land_log
