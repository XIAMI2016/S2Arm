# native-test-dirty_readwait：回写读时等（nvn_dirty.c nvn_dirty_rw_*）——真 PROT_NONE、真缺页，不需要 GPU / 游戏
NATIVE_TEST_OWN += dirty_readwait
.PHONY: native-test-dirty_readwait
native-test-dirty_readwait:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -Iruntime/include -o $(BUILD)/tests/t_dirty_readwait graphics/nvn/tests/t_dirty_readwait.c graphics/nvn/gfx/nvn/nvn_dirty.c -lpthread
	$(BUILD)/tests/t_dirty_readwait
TEST_TARGETS += native-test-dirty_readwait
