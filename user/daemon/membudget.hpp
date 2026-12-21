// Budget di memoria unico del demone. Non si contano le singole allocazioni: si misura l'RSS vero (dopo aver restituito
// al sistema le arene libere) e ogni attivita' dimensiona le proprie finestre su cio' che resta. Cosi' anche lo stato
// permanente (elenco dei file, cache) pesa sul budget senza contabilita' a parte. Le attivita' girano una alla volta.
#pragma once
#include <malloc.h>
#include <cstdint>
#include "resources.hpp"

namespace hfs {

struct MemBudget {
    uint64_t limit = 0;                       // 0 = senza tetto
    uint64_t avail() const {
        if (!limit) return UINT64_MAX;
        malloc_trim(0);
        uint64_t rss = res::rss_bytes();
        return limit > rss ? limit - rss : 0;
    }
    // Quota per un'attivita': al piu' `want`, al piu' `num/den` di cio' che resta.
    uint64_t share(uint64_t want, unsigned num, unsigned den) const {
        uint64_t a = avail();
        if (a == UINT64_MAX) return want;
        return std::min<uint64_t>(want, a / den * num);
    }
};

}  // namespace hfs
