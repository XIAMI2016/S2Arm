# native-test-iml_text：本单测的构建规则（runtime/build.mk 末尾按 runtime/tests/mk/*.mk 收进来）
# 「缺提高内存上限」提示按签名来源选措辞（ios/iml_text.m，只用 Foundation，Mac 上跑）：真描述文件经 ios/prov_expiry.m 解析判「第三方 / 通配描述文件重签」
NATIVE_TEST_OWN += iml_text
.PHONY: native-test-iml_text
native-test-iml_text:
	@mkdir -p $(BUILD)/tests
	$(CC) $(CFLAGS) -fobjc-arc -framework Foundation -o $(BUILD)/tests/t_iml_text runtime/tests/t_iml_text.m ios/iml_text.m ios/prov_expiry.m
	timeout 30 $(BUILD)/tests/t_iml_text
TEST_TARGETS += native-test-iml_text
