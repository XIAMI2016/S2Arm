# native-test-guest_why：游戏自己中止时写明原因（guest_why.c 记录与 Break 时打出、guest_why.S 异常尾跳桩；只 Mac：假内存可读判定用 Mach）
NATIVE_TEST_OWN += guest_why
ifeq ($(S2A_UNAME),Darwin)
.PHONY: native-test-guest_why
native-test-guest_why:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) $(NATIVE_INC) -DS2A_UNIT_TEST -o $(BUILD)/tests/t_guest_why runtime/tests/t_guest_why.c runtime/src/guest_why.c runtime/src/guest_why.S
	$(BUILD)/tests/t_guest_why
TEST_TARGETS += native-test-guest_why
endif
