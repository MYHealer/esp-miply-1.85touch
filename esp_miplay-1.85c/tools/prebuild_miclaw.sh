#!/usr/bin/env bash
# prebuild_miclaw.sh — build 前自动刷新 miclaw token 并注入固件。
# 移植自: E:\\逆向工程\\小米互通互联服务\\02-工具脚本\\refresh_miclaw_token.py
#
# 流程:
#   1) refresh_miclaw_token.py  — 用 xiaomi_session.json 的 passToken 续登 sid=miclaw
#                                （token 有效时静默续期；失效且无法续登则失败仅告警）
#   2) update_creds.py          — 读 .runtime/miclaw_auth.json 最新 serviceToken
#                                注入 components/xiaoai_voice/include/xiaoai_creds.h
#   失败不阻塞编译（沿用旧 token，配合 agent-api 401 会提示）。
set -u
cd "$(dirname "$0")/.." || exit 1
RT_DIR='E:\逆向工程\小米互通互联服务\02-工具脚本'

echo "== [prebuild] 刷新 miclaw token =="
if [ -f "$RT_DIR/refresh_miclaw_token.py" ]; then
    (cd "$RT_DIR" && python refresh_miclaw_token.py) \
        && echo "  ✓ 续登成功" \
        || echo "  ⚠ 续登跳过（沿用旧 token）"
else
    echo "  ⚠ 缺 refresh_miclaw_token.py，跳过错"
fi

echo "== [prebuild] 注入最新 token 到固件 =="
python tools/update_creds.py \
    --rt "$RT_DIR\.runtime" \
    && : \
    || echo "  ⚠ 注入失败，沿用现头"