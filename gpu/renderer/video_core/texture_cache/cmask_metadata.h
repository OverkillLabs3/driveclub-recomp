#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <type_traits>
namespace DcCmaskMetadata {
template <class Iterator> decltype(auto) Value(Iterator& it) {
    if constexpr (requires { it.value(); }) {
        return (it.value());
    } else {
        return (it->second);
    }
}
// Every function below is a leaf: registry operations only, no callers' locks,
// scheduler, image traversal, logging, or external callbacks under this mutex.
template <class Mutex, class Map, class Address, class Kind>
std::optional<Kind> Query(Mutex& mutex, const Map& entries, Address address,
                          Kind revoked) {
    std::scoped_lock lock{mutex};
    const auto it = entries.find(address);
    if (it == entries.end() || Value(it).type == revoked) {
        return std::nullopt;
    }
    return Value(it).type;
}
template <class Mutex, class Map, class Address, class Kind>
bool Cleared(Mutex& mutex, const Map& entries, Address address, unsigned slice,
             Kind revoked) {
    std::scoped_lock lock{mutex};
    const auto it = entries.find(address);
    return it != entries.end() && Value(it).type != revoked &&
           (Value(it).clear_mask & (1u << slice));
}
template <class Mutex, class Map, class Address, class Kind>
bool Clear(Mutex& mutex, Map& entries, Address address, Kind revoked) {
    std::scoped_lock lock{mutex};
    const auto it = entries.find(address);
    if (it == entries.end() || Value(it).type == revoked) {
        return false;
    }
    Value(it).clear_mask = -1;
    return true;
}
template <class Mutex, class Map, class Address, class Kind>
bool Touch(Mutex& mutex, Map& entries, Address address, unsigned slice,
           bool clear, Kind revoked) {
    std::scoped_lock lock{mutex};
    const auto it = entries.find(address);
    if (it == entries.end() || Value(it).type == revoked) {
        return false;
    }
    if (clear) {
        Value(it).clear_mask |= 1u << slice;
    } else {
        Value(it).clear_mask &= ~(1u << slice);
    }
    return true;
}
// `replace_kind`: metadata of another kind at the address is replaced, and its kind returned (the game reuses the
// address: a depth target's HTILE where a colour target's CMASK was registered). Without it the entry kept its first
// kind, and the HTILE's clears found nothing to clear there (Clear refuses a revoked CMASK entry): the depth target
// was never cleared again (DriveClub in VR at the larger eye sizes: the mirror's scene, its world went black).
template <class Mutex, class Map, class Address, class Entry, class Kind>
std::optional<Kind> Register(Mutex& mutex, Map& entries, Address address, Entry initial,
                             Kind cmask, Kind revoked, bool replace_kind = false) {
    std::scoped_lock lock{mutex};
    const auto [it, inserted] = entries.emplace(address, initial);
    if (inserted) {
        return std::nullopt;
    }
    if (initial.type == cmask && Value(it).type == revoked) {
        Value(it).type = cmask;
        // Restoring CMask intentionally preserves the existing clear_mask.
        return std::nullopt;
    }
    if (replace_kind && Value(it).type != initial.type) {
        const Kind old = Value(it).type;
        Value(it) = initial;
        return old;
    }
    return std::nullopt;
}
template <class Mutex, class Map, class Addresses>
void Erase(Mutex& mutex, Map& entries, const Addresses& addresses) {
    bool any = false;
    for (const auto address : addresses) {
        if (address) {
            any = true;
            break;
        }
    }
    if (!any) {
        return;
    }
    std::scoped_lock lock{mutex};
    for (const auto address : addresses) {
        if (address) {
            entries.erase(address);
        }
    }
}
template <class Mutex, class Map, class Address, class Kind>
void EraseOwned(Mutex& mutex, Map& entries, Address cmask_addr, Address fmask_addr,
                Address htile_addr, Kind cmask, Kind fmask, Kind htile, Kind revoked) {
    if (!cmask_addr && !fmask_addr && !htile_addr) {
        return;
    }
    std::scoped_lock lock{mutex};
    const auto erase_if = [&](Address address, auto matches) {
        if (!address) {
            return;
        }
        if (const auto it = entries.find(address); it != entries.end() && matches(Value(it).type)) {
            entries.erase(address);
        }
    };
    erase_if(cmask_addr, [&](Kind k) { return k == cmask || k == revoked; });
    erase_if(fmask_addr, [&](Kind k) { return k == fmask; });
    erase_if(htile_addr, [&](Kind k) { return k == htile; });
}
struct Revocation {
    std::size_t count = 0;
    std::uint64_t first = 0;
};
template <class Mutex, class Map, class Address, class Size, class Kind,
          class Generation>
Revocation Revoke(Mutex& mutex, Map& entries, Address begin, Size size,
                  Kind cmask, Kind revoked, Generation& generation,
                  std::type_identity_t<std::optional<Kind>> htile = std::nullopt) {
    std::scoped_lock lock{mutex};
    Revocation result;
    for (;;) {
        Address erased[16];
        std::size_t erase_count = 0;
        bool more = false;
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            const auto address = it->first;
            // Metadata that starts inside a page shares it with other data: the guest writing
            // that data dirties the page without touching the metadata, so only page-aligned
            // bases are revoked (revoking the others turned the interior mirrors black).
            if (address < begin || address - begin >= size || (address & 0xfff) != 0) {
                continue;
            }
            const Kind kind = Value(it).type;
            if (kind == cmask) {
                Value(it).type = revoked;
                if (!result.count) {
                    result.first = address;
                }
                ++result.count;
            } else if (htile && kind == *htile) {
                if (erase_count < 16) {
                    erased[erase_count++] = address;
                } else {
                    more = true;
                }
            }
        }
        for (std::size_t i = 0; i < erase_count; ++i) {
            entries.erase(erased[i]);
            if (!result.count) {
                result.first = erased[i];
            }
            ++result.count;
        }
        if (!more) {
            break;
        }
    }
    if (result.count) {
        generation.fetch_add(1, std::memory_order_acq_rel);
    }
    return result;
}
} // namespace DcCmaskMetadata
