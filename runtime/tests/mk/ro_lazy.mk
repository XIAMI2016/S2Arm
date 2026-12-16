# nn::ro 懒绑定交接（#858）：完整原生生产对象 + 出包 C 改写器产物，合成模块按 SDK nn::ro 布局。
NATIVE_TEST_OWN += ro_lazy
ifeq ($(S2A_UNAME),Darwin)
$(BUILD)/tests/t_ro_lazy: runtime/tests/t_ro_lazy.c $(NVN_TEST_HOST_OBJS)
	$(CC) $(CFLAGS) $(NATIVE_INC) -o $@ $< $(NVN_TEST_HOST_OBJS) $(S2A_HOST_WEAK) $(NVN_TEST_HOST_LIBS)
.PHONY: native-test-ro_lazy
native-test-ro_lazy: $(BUILD)/tests/t_ro_lazy
	python3 runtime/tests/ro_lazy/prepare.py $(BUILD)/tests/ro_lazy
	$(BUILD)/tests/t_ro_lazy $(BUILD)/tests/ro_lazy
	python3 runtime/tests/ro_lazy/prepare.py $(BUILD)/tests/ro_lazy_old old   # 老 SDK 形态（单数 RestoreFunction、+0xb0）
	$(BUILD)/tests/t_ro_lazy $(BUILD)/tests/ro_lazy_old
	python3 runtime/tests/ro_lazy/prepare.py $(BUILD)/tests/ro_lazy_em em   # 单数 RestoreFunction(unsigned long)、+0xb0：按名字前缀认（完整签名不同）
	$(BUILD)/tests/t_ro_lazy $(BUILD)/tests/ro_lazy_em
	python3 runtime/tests/ro_lazy/prepare.py $(BUILD)/tests/ro_lazy_cb cb   # 更新的 SDK（RestoreFunctions 带回调参数、开头 retab 早退）
	$(BUILD)/tests/t_ro_lazy $(BUILD)/tests/ro_lazy_cb
	python3 runtime/tests/ro_lazy/prepare.py $(BUILD)/tests/ro_lazy_early early   # RestoreFunctions 开头提前 ret（按符号长度扫全身）
	$(BUILD)/tests/t_ro_lazy $(BUILD)/tests/ro_lazy_early
	python3 runtime/tests/ro_lazy/prepare.py $(BUILD)/tests/ro_lazy_oob oob   # 符号记长越出模块映像：拒认、入口字段留 0
	$(BUILD)/tests/t_ro_lazy $(BUILD)/tests/ro_lazy_oob
	python3 runtime/tests/ro_lazy/prepare.py $(BUILD)/tests/ro_lazy_ambig ambig   # 两个不同偏移：拒认、入口字段留 0
	$(BUILD)/tests/t_ro_lazy $(BUILD)/tests/ro_lazy_ambig
	python3 runtime/tests/ro_lazy/prepare.py $(BUILD)/tests/ro_lazy_nosize nosize   # cb 形态、符号不记长度：不停在改写后的早退 ret 上
	$(BUILD)/tests/t_ro_lazy $(BUILD)/tests/ro_lazy_nosize
TEST_TARGETS += native-test-ro_lazy
endif
