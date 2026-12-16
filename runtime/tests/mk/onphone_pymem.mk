# native-test-onphone_pymem：ios/onphone_pymem.m（手机出包 Python 大块走 mmap）的单测；本文件给出假的 PyMem_Get/SetAllocator
NATIVE_TEST_OWN += onphone_pymem
ifeq ($(S2A_UNAME),Darwin)
.PHONY: native-test-onphone_pymem
native-test-onphone_pymem:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -o $(BUILD)/tests/t_onphone_pymem runtime/tests/t_onphone_pymem.c ios/onphone_pymem.m
	$(BUILD)/tests/t_onphone_pymem
TEST_TARGETS += native-test-onphone_pymem
endif
