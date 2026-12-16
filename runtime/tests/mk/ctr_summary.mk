# native-test-ctr_summary：容器摘要（runtime/src/ctr_summary.h，纯 C 头文件，iOS 宿主开局后台线程用）：对临时目录手算期望
NATIVE_TEST_OWN += ctr_summary
.PHONY: native-test-ctr_summary
native-test-ctr_summary:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) $(NATIVE_INC) -o $(BUILD)/tests/t_ctr_summary runtime/tests/t_ctr_summary.c
	$(BUILD)/tests/t_ctr_summary
TEST_TARGETS += native-test-ctr_summary
