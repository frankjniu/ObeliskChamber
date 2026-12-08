// SPDX-License-Identifier: GPL-3.0-or-later
// .NET's Array.Sort for int keys with a comparison (introsort: insertion sort up to 16 elements, median-of-three quicksort, heap sort past
// the depth limit). The renderer sorts mixes by their distance from the final mix with it, and equal distances keep the order this
// exact algorithm leaves them in, which decides the order of the frame's commands. Written after .NET runtime's ArraySortHelper<T>
// (System.Private.CoreLib, MIT), as Ryujinx.Audio uses it (MIT).
#pragma once
#include <bit>
#include <cstdint>
#include <utility>

namespace nxrt::audio_native::netsort {

constexpr int32_t kInsertionThreshold = 16;

template <class C>
void swap_if_greater(int32_t* k, C& cmp, int32_t i, int32_t j) {
    if (cmp(k[i], k[j]) > 0) std::swap(k[i], k[j]);
}

template <class C>
void insertion(int32_t* k, int32_t n, C& cmp) {
    for (int32_t i = 0; i < n - 1; i++) {
        const int32_t t = k[i + 1];
        int32_t j = i;
        while (j >= 0 && cmp(t, k[j]) < 0) {
            k[j + 1] = k[j];
            j--;
        }
        k[j + 1] = t;
    }
}

template <class C>
void down_heap(int32_t* k, int32_t i, int32_t n, C& cmp) {
    const int32_t d = k[i - 1];
    while (i <= n >> 1) {
        int32_t child = 2 * i;
        if (child < n && cmp(k[child - 1], k[child]) < 0) child++;
        if (!(cmp(d, k[child - 1]) < 0)) break;
        k[i - 1] = k[child - 1];
        i = child;
    }
    k[i - 1] = d;
}

template <class C>
void heap(int32_t* k, int32_t n, C& cmp) {
    for (int32_t i = n >> 1; i >= 1; i--) down_heap(k, i, n, cmp);
    for (int32_t i = n; i > 1; i--) {
        std::swap(k[0], k[i - 1]);
        down_heap(k, 1, i - 1, cmp);
    }
}

template <class C>
int32_t partition(int32_t* k, int32_t n, C& cmp) {
    const int32_t hi = n - 1, mid = hi >> 1;
    swap_if_greater(k, cmp, 0, mid);
    swap_if_greater(k, cmp, 0, hi);
    swap_if_greater(k, cmp, mid, hi);
    const int32_t pivot = k[mid];
    std::swap(k[mid], k[hi - 1]);
    int32_t left = 0, right = hi - 1;
    while (left < right) {
        while (cmp(k[++left], pivot) < 0) {
        }
        while (cmp(pivot, k[--right]) < 0) {
        }
        if (left >= right) break;
        std::swap(k[left], k[right]);
    }
    if (left != hi - 1) std::swap(k[left], k[hi - 1]);
    return left;
}

template <class C>
void intro(int32_t* k, int32_t n, int32_t depth, C& cmp) {
    while (n > 1) {
        if (n <= kInsertionThreshold) {
            if (n == 2) {
                swap_if_greater(k, cmp, 0, 1);
            } else if (n == 3) {
                swap_if_greater(k, cmp, 0, 1);
                swap_if_greater(k, cmp, 0, 2);
                swap_if_greater(k, cmp, 1, 2);
            } else {
                insertion(k, n, cmp);
            }
            return;
        }
        if (depth == 0) {
            heap(k, n, cmp);
            return;
        }
        depth--;
        const int32_t p = partition(k, n, cmp);
        intro(k + p + 1, n - (p + 1), depth, cmp);
        n = p;
    }
}

// Sorts `n` keys in place; cmp(a, b) returns <0, 0 or >0.
template <class C>
void sort(int32_t* keys, int32_t n, C cmp) {
    if (n > 1) intro(keys, n, 2 * static_cast<int32_t>(std::bit_width(static_cast<uint32_t>(n))), cmp);
}

}  // namespace nxrt::audio_native::netsort
