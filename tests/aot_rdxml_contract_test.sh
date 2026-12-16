#!/bin/bash
# 契约单测：引用 S2A.Services 的 NativeAOT 工程都带 services/aot/rd.xml（金手指泛型，#3025）：bash tests/aot_rdxml_contract_test.sh
exec python3 "$(dirname "$0")/aot_rdxml_contract_test.py"
