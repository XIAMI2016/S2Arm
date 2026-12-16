#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
# 门禁覆盖：tests/onphone_py_suite_test.sh
# 手机出包（pack/onphone）几支 Python 单测的门禁入口：各自几秒、不要游戏、不要原生库（bp_src 用本机 Metal 编两份小库）。逐支跑，任一支红整体红
set -u
H=$(cd "$(dirname "$0")/.." && pwd); cd "$H" || exit 1
bad=0
"${S2A_PY:-python3}" "$H/tests/onphone_audit_dirfd_test.py" || { echo "【红】tests/onphone_audit_dirfd_test.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/onphone_audit_pyc_test.py" || { echo "【红】tests/onphone_audit_pyc_test.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/onphone_run_root_test.py" || { echo "【红】tests/onphone_run_root_test.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/onphone_inproc_win_test.py" || { echo "【红】tests/onphone_inproc_win_test.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/onphone_pso_sources_test.py" || { echo "【红】tests/onphone_pso_sources_test.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/onphone_subset_manifest_test.py" || { echo "【红】tests/onphone_subset_manifest_test.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/onphone_tools_identity_test.py" || { echo "【红】tests/onphone_tools_identity_test.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/onphone_loud_test.py" || { echo "【红】tests/onphone_loud_test.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/onphone_multi_source_test.py" || { echo "【红】tests/onphone_multi_source_test.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/onphone_bp_src_test.py" || { echo "【红】tests/onphone_bp_src_test.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/prebuilt_digest_preflight_test.py" || { echo "【红】tests/prebuilt_digest_preflight_test.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/test_onphone_stage_guard.py" || { echo "【红】tests/test_onphone_stage_guard.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/onphone_sysdata_test.py" || { echo "【红】tests/onphone_sysdata_test.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/onphone_fail_detail_test.py" || { echo "【红】tests/onphone_fail_detail_test.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/onphone_resume_imports_test.py" || { echo "【红】tests/onphone_resume_imports_test.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/test_srcpack_content_min.py" || { echo "【红】tests/test_srcpack_content_min.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/onphone_parity_test.py" || { echo "【红】tests/onphone_parity_test.py 退出非 0"; bad=1; }
"${S2A_PY:-python3}" "$H/tests/onphone_uilayout_test.py" || { echo "【红】tests/onphone_uilayout_test.py 退出非 0"; bad=1; }
[ $bad = 0 ] && echo "🟢 onphone_py_suite 全通" || echo "🔴 onphone_py_suite 有红"
exit $bad
