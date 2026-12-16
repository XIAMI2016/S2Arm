# native-test-mem_cap：宿主内存看门狗上限（graphics/nvn/gfx/nvn/mem_cap.h）；runtime/build.mk 按 runtime/tests/mk/*.mk 收进来
NATIVE_TEST_OWN += mem_cap
.PHONY: native-test-mem_cap
native-test-mem_cap:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -o $(BUILD)/tests/t_mem_cap runtime/tests/t_mem_cap.c
	$(BUILD)/tests/t_mem_cap
TEST_TARGETS += native-test-mem_cap
