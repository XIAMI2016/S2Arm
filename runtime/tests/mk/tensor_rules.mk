# native-test-tensor_rules：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来；新单测只新增一个分片，不改 build.mk）
# 张量核超分网络顶替的共用规则（graphics/nvn/gfx/nvn/tensor_rules.h，苹果与安卓同一份）：识别、输出域、选图、两族有效区域、换域公式，纯函数
NATIVE_TEST_OWN += tensor_rules
.PHONY: native-test-tensor_rules
native-test-tensor_rules:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -o $(BUILD)/tests/t_tensor_rules graphics/nvn/tests/t_tensor_rules.c -lm
	$(BUILD)/tests/t_tensor_rules
TEST_TARGETS += native-test-tensor_rules
