# native-test-qprompt_host: fullscreen self-check auto revert on the host side (runtime/src/qprompt_host.c widen_auto_revert); fullscreen the player turned on only logs (founder 12-06)
NATIVE_TEST_OWN += qprompt_host
.PHONY: native-test-qprompt_host
native-test-qprompt_host:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) $(NATIVE_INC) -o $(BUILD)/tests/t_qprompt_host runtime/tests/t_qprompt_host.c runtime/src/qprompt_host.c
	$(BUILD)/tests/t_qprompt_host
TEST_TARGETS += native-test-qprompt_host
