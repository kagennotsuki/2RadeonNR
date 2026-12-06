// r28 票据环选槽纯函数：供 ffx_core_reuse.cpp 与单测共用，只做计算不读写全局状态。
#pragma once

// 影子选择器：票据环"会选哪个槽"的上界估计（没有 LEASED/DROP 语义，见拆分文档 §7 第 6 条）。
// 条件：valid[i] 且 tags[i] > lastCons；在其中取最大 tag。返回槽号 0..5，没有新票返回 -1（NO_NEW）。
// 同值时取下标小的（正常情况下 slot = T%6，同一 T 不会出现在两个槽）。
inline int R28Pick(const int tags[6], const bool valid[6], int lastCons) {
    int best = -1, bestT = lastCons;
    for (int i = 0; i < 6; ++i) {
        if (!valid[i]) continue;
        if (tags[i] > bestT) { bestT = tags[i]; best = i; }
    }
    return best;
}

// EpochFirstT 规则（epoch 只在 CPU 侧判定）：T < EpochFirstT 或无效负值一律丢弃。
inline bool R28EpochAccept(int T, int epochFirstT) {
    return T >= 0 && T >= epochFirstT;
}
