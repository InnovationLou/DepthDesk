#pragma once

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace bm {

inline std::wstring trim(std::wstring_view text) {
    const auto left = text.find_first_not_of(L" \t\r\n");
    if (left == text.npos) return {};
    return std::wstring(text.substr(left, text.find_last_not_of(L" \t\r\n") + 1 - left));
}

inline std::wstring upper(std::wstring s) {
    for (auto& c : s)
        if (c >= L'a' && c <= L'z') c -= L'a' - L'A';
    return s;
}

inline std::wstring ticker(std::wstring_view text) {
    auto code = upper(trim(text));
    if (code.starts_with(L"US.")) code.erase(0, 3);
    if (code.empty() || code.size() > 29 || code.find_first_of(L".-_") == 0 ||
        code.find_first_not_of(L"ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_") != code.npos ||
        code.find_last_of(L".-_") == code.size()-1 || code.find(L"..") != code.npos)
        return {};
    return code;
}

struct Security {
    std::wstring code, name, keywords;
    bool fund;
};

class Symbols {
    std::vector<Security> entries_;
    std::unordered_map<std::wstring, std::size_t> ids_;
public:
    void add(std::wstring code, std::wstring name, bool fund = false) {
        code = ticker(code);
        if (code.empty()) return;
        auto [it, added] = ids_.emplace(code, entries_.size());
        if (added) entries_.push_back({code, name, upper(name), fund});
        else {
            auto& s = entries_[it->second];
            s.keywords += L" " + upper(name);
            s.fund |= fund;
        }
    }

    Symbols() {
        add(L"NVDA", L"英伟达 NVIDIA");
        add(L"TSLA", L"特斯拉 Tesla");
        add(L"AAPL", L"苹果 Apple");
        add(L"MSFT", L"微软 Microsoft");
        add(L"AMZN", L"亚马逊 Amazon");
        add(L"GOOGL", L"谷歌 Alphabet Google A");
        add(L"GOOG", L"谷歌 Alphabet Google C");
        add(L"META", L"Meta 脸书 Facebook");
        add(L"AMD", L"超威半导体 Advanced Micro Devices");
        add(L"AVGO", L"博通 Broadcom");
        add(L"TSM", L"台积电 TSMC");
        add(L"MU", L"美光 Micron");
        add(L"INTC", L"英特尔 Intel");
        add(L"NFLX", L"奈飞 Netflix");
        add(L"PLTR", L"帕兰提尔 Palantir");
        add(L"BRK.B", L"伯克希尔 Berkshire Hathaway B");
        add(L"COIN", L"Coinbase");
        add(L"MSTR", L"微策略 Strategy MicroStrategy");
        add(L"BABA", L"阿里巴巴 Alibaba");
        add(L"PDD", L"拼多多 PDD Holdings");
        add(L"NIO", L"蔚来 NIO");
        add(L"FUTU", L"富途 Futu Holdings");
        add(L"SPY", L"标普500 SPDR S&P 500", true);
        add(L"QQQ", L"纳斯达克100 Invesco Nasdaq 100", true);
        add(L"IWM", L"罗素2000 iShares Russell 2000", true);
        add(L"VOO", L"标普500 Vanguard S&P 500", true);
        add(L"DIA", L"道琼斯 SPDR Dow Jones", true);
        add(L"TQQQ", L"三倍做多纳指 ProShares UltraPro QQQ", true);
        add(L"SQQQ", L"三倍做空纳指 ProShares UltraPro Short QQQ", true);
        add(L"SOXL", L"三倍做多半导体 Direxion Semiconductor Bull", true);
        add(L"GLD", L"黄金 SPDR Gold Shares", true);
    }

    std::size_t size() const { return entries_.size(); }

    std::vector<Security> search(std::wstring text, std::size_t limit = 80) const {
        text = upper(trim(text));
        if (text.starts_with(L"US.")) text.erase(0, 3);
        std::array<std::vector<std::size_t>, 4> ranks;
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            const auto& s = entries_[i];
            if (text == L"ETF" && !s.fund) continue;
            const auto rank = s.code == text ? 0 : s.code.starts_with(text) ? 1 :
                s.keywords.find(text) != text.npos || (text == L"ETF" && s.fund) ? 2 :
                s.code.find(text) != text.npos ? 3 : -1;
            if (rank >= 0 && ranks[rank].size() < limit) ranks[rank].push_back(i);
        }
        std::vector<Security> results;
        for (auto& rank : ranks)
            for (auto index : rank) {
                results.push_back(entries_[index]);
                if (results.size() >= limit) return results;
            }
        const auto code = ticker(text);
        if (!code.empty() && code != L"ETF" && !ids_.contains(code))
            results.push_back({code, L"按输入代码连接", {}, false});
        return results;
    }
};

} // namespace bm
