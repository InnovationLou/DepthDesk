#include "symbols.hpp"
#include <iostream>
#include <stdexcept>

int main() try {
    bm::Symbols list;
    auto first = [&](const wchar_t* key, const wchar_t* code) {
        auto found = list.search(key);
        if (found.empty() || found.front().code != code) {
            std::wcerr << L"Query " << key << L": expected " << code << L", got "
                       << (found.empty() ? L"(empty)" : found.front().code) << L"\n";
            throw std::runtime_error("Wrong ticker or rank");
        }
    };
    first(L"us.nvda ", L"NVDA");
    first(L"英伟达", L"NVDA");
    first(L"nVidIa", L"NVDA");
    first(L"tesla", L"TSLA");
    first(L"电", L"TSM");
    first(L"qqq", L"QQQ");
    first(L"ETF", L"SPY");
    for (const auto& s : list.search(L"ETF")) if (!s.fund) return 3;
    first(L"brk.b", L"BRK.B");
    first(L"ZXNEW", L"ZXNEW");
    auto n = list.size();
    list.add(L"US.NVDA", L"Nvidia Corp 英偉達");
    if (list.size() != n) return 1;
    first(L"英偉達", L"NVDA");
    list.add(L"TESLA", L"Exact matches first");
    first(L"tesla", L"TESLA");
    first(L"TESL", L"TESLA");
    if (!bm::ticker(L"bad symbol").empty() || !bm::ticker(L"US.").empty() ||
        !bm::ticker(L"NVDA/QQQ").empty() || !list.search(L"没找到").empty()) return 2;
    std::cout << "Symbol ranking, aliases, duplicate merge, ETF and fallback passed.\n";
    return 0;
} catch (const std::exception& ex) {
    std::cerr << ex.what() << "\n";
    return 1;
}
