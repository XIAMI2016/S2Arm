# native-test-buf_log_coalesce：rp_buf.c resolve_log 跨 64 页字合并连续脏区间宿主单测。
NATIVE_TEST_OWN += buf_log_coalesce
ifeq ($(shell uname -s),Darwin)
BUF_LOG_COALESCE_LINK = -Wl,-dead_strip -Wl,-exported_symbol,_main $(NVN_REPLAY_WEAK)
else
BUF_LOG_COALESCE_LINK = -Wl,--gc-sections
endif
.PHONY: native-test-buf_log_coalesce
native-test-buf_log_coalesce:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -O1 -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror -pthread -ffunction-sections -fdata-sections -Igraphics/nvn/replay -Igraphics/nvn/gfx/nvn -Igraphics/nvn/gfx/nvn/include -Igraphics/nvn/gfx/tex -Igraphics/nvn/gfx \
	  $(BUF_LOG_COALESCE_LINK) -o $(BUILD)/tests/t_buf_log_coalesce graphics/nvn/tests/t_buf_log_coalesce.c
	timeout 30 $(BUILD)/tests/t_buf_log_coalesce
TEST_TARGETS += native-test-buf_log_coalesce
