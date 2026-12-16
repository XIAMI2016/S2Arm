# native-test-ask_pick：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
NATIVE_TEST_OWN += ask_pick
# 开局前提示页「只认第一次点」（ios/ask_pick.h）：纯 C，各主机都能编
.PHONY: native-test-ask_pick
native-test-ask_pick:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -o $(BUILD)/tests/t_ask_pick runtime/tests/t_ask_pick.c
	$(BUILD)/tests/t_ask_pick
TEST_TARGETS += native-test-ask_pick
