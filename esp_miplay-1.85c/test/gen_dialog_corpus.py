"""
3k 对话语料生成器 — 从 nlu_mega_train.TESTS 分层抽样 3000 条
用法: python test/gen_dialog_corpus.py

产出: test/dialog_corpus.json
  [{id, text, expected_domain, expected_route}, ...]
"""
import sys, os, json, random, importlib.util
sys.stdout.reconfigure(encoding='utf-8', errors='replace')
sys.path.insert(0, os.path.dirname(__file__))

spec = importlib.util.spec_from_file_location(
    'nlu_mega_train', os.path.join(os.path.dirname(__file__), 'nlu_mega_train.py'))
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)

TARGET = 3000
SEED = 20261102

def build_corpus():
    # 去重（同一文本保留首个期望域）
    seen = {}
    for text, domain in m.TESTS:
        if text not in seen:
            seen[text] = domain

    # 分层分桶
    buckets = {}
    for text, domain in seen.items():
        r = m.route(text)
        buckets.setdefault(r, []).append(text)

    random.seed(SEED)
    corpus = []
    routes = sorted(buckets.keys())
    total_unique = len(seen)
    for r in routes:
        items = buckets[r][:]      # 已按插入序，避免全打乱丢语义分布
        random.shuffle(items)
        # 按路由占比分配名额（保底 5 条/路由）
        quota = max(5, int(TARGET * len(items) / total_unique))
        take = items[:quota]
        for t in take:
            corpus.append({
                "text": t,
                "expected_domain": m.classify(t),
                "expected_route": r,
            })

    # 不足则从剩余池补到 TARGET
    used = {c["text"] for c in corpus}
    remain = [t for t in seen if t not in used]
    random.shuffle(remain)
    for t in remain[:max(0, TARGET - len(corpus))]:
        corpus.append({
            "text": t,
            "expected_domain": m.classify(t),
            "expected_route": m.route(t),
        })

    # 截断到 TARGET，重排 id
    corpus = corpus[:TARGET]
    for i, c in enumerate(corpus, 1):
        c["id"] = i
    return corpus

if __name__ == '__main__':
    corpus = build_corpus()
    out = os.path.join(os.path.dirname(__file__), 'dialog_corpus.json')
    with open(out, 'w', encoding='utf-8') as f:
        json.dump(corpus, f, ensure_ascii=False, indent=1)
    from collections import Counter
    rc = Counter(c["expected_route"] for c in corpus)
    dc = Counter(c["expected_domain"] for c in corpus)
    print(f"corpus → {out}  n={len(corpus)}")
    print("domains:", dict(dc))
    print("routes:", dict(rc))
