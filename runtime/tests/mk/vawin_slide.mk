# native-test-vawin_slide：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
NATIVE_TEST_OWN += vawin_slide
ifeq ($(S2A_UNAME),Darwin)
.PHONY: native-test-vawin_slide
native-test-vawin_slide: $(TEST_VAGUARD)
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) $(NATIVE_INC) -DS2A_UNIT_TEST -o $(BUILD)/tests/t_vawin_slide runtime/tests/t_vawin_slide.c runtime/src/vawin.c -Wl,-weak_library,$(TEST_VAGUARD)
	$(BUILD)/tests/t_vawin_slide
TEST_TARGETS += native-test-vawin_slide
endif
