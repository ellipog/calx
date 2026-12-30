#include "builtins.h"

#include <cctype>
#include <cstdint>

namespace calx {

namespace {

// Which types a row is for.
enum : std::uint32_t {
    kStr = 1u << 0, kString = 1u << 1, kList = 1u << 2, kArray = 1u << 3, kArenaList = 1u << 4, kHeap = 1u << 5,
    kDeque = 1u << 6, kMap = 1u << 7, kSet = 1u << 8, kJava = 1u << 9, kFastutil = 1u << 10, kLinked = 1u << 11,
    kSorted = 1u << 12, kSlotMap = 1u << 13, kHandle = 1u << 14, kOptional = 1u << 15, kInt = 1u << 16,
    kSigned = 1u << 17, kUnsigned = 1u << 18, kFloat = 1u << 19, kArena = 1u << 20, kSender = 1u << 21,
    kReceiver = 1u << 22, kThread = 1u << 23, kLibrary = 1u << 24, kPointer = 1u << 25, kMutPointer = 1u << 26,
    kBox = 1u << 27, kChar = 1u << 28, kUsize = 1u << 29, kTextList = 1u << 30, kCopy = 1u << 31,
};
constexpr std::uint32_t kText = kStr | kString, kTable = kMap | kSet, kSequence = kList | kArray, kLists = kList | kArenaList,
                        kNumber = kInt | kFloat, kGrows = kLists | kHeap | kDeque | kSlotMap,
                        kSized = kText | kSequence | kArenaList | kHeap | kDeque | kTable | kSlotMap;

struct Row {
    std::uint32_t types;
    std::string_view signature;
    std::string_view doc;
};

constexpr Row kMethods[] = {
    {kSized, "len() -> usize", "How many there are: elements, keys, or the bytes of text."},
    {kSized, "is_empty() -> bool", "Whether the length is 0."},
    {kCopy, "copy() -> Self", "A copy that owns its own memory, with a copy of everything it holds."},

    // Text.
    {kText, "byte_at(i: usize) -> u8", "The byte at offset `i`. Panics if `i` is past the end."},
    {kText, "contains(t: str) -> bool", "Whether `t` appears in it. Every string contains `\"\"`."},
    {kText, "starts_with(t: str) -> bool", "Whether it begins with `t`."},
    {kText, "ends_with(t: str) -> bool", "Whether it ends with `t`."},
    {kText, "find(t: str) -> usize?", "The byte offset where `t` first starts, or `none`."},
    {kText, "find_last(t: str) -> usize?", "The byte offset where `t` last starts, or `none`."},
    {kText, "trim() -> Self", "The text without the whitespace at both ends, as a part of it."},
    {kText, "trim_start() -> Self", "The text without the whitespace at the start, as a part of it."},
    {kText, "trim_end() -> Self", "The text without the whitespace at the end, as a part of it."},
    {kText, "trim_prefix(t: str) -> Self", "The text without `t` at the start, once, if it's there."},
    {kText, "trim_suffix(t: str) -> Self", "The text without `t` at the end, once, if it's there."},
    {kText, "split(t: str) -> List<String>", "The parts between each `t`, empty parts too. `\"\"` splits into the runes."},
    {kText, "split_once(t: str) -> (String, String)?", "The parts before and after the first `t`, or `none` if there's no `t`."},
    {kText, "split_whitespace() -> List<String>", "The words between whitespace, with no empty ones."},
    {kText, "lines() -> List<String>", "The lines, each without the `\\n`, `\\r\\n` or `\\r` that ends it."},
    {kText, "replace(from: str, to: str) -> String", "A new string with every `from` replaced by `to`."},
    {kText, "repeat(n: usize) -> String", "A new string of the text `n` times."},
    {kText, "pad_start(width: usize, r: rune) -> String", "A new string of at least `width` runes, with `r` added at the start."},
    {kText, "pad_end(width: usize, r: rune) -> String", "A new string of at least `width` runes, with `r` added at the end."},
    {kText, "runes()", "Goes over the runes in a `for` loop: `for r in s.runes()`."},
    {kText, "chars()", "Goes over the UTF-16 units in a `for` loop, as Java's `chars()` does."},
    {kText, "to_bytes() -> List<u8>", "A copy of the bytes, which `String.from_utf8` turns back into text."},
    {kText, "to_lower_root() -> String", "A new string in lowercase, as Java's `toLowerCase(Locale.ROOT)`."},
    {kText, "to_upper_root() -> String", "A new string in uppercase, as Java's `toUpperCase(Locale.ROOT)`."},
    {kText, "utf16_len() -> usize", "The number of UTF-16 units: Java's `String.length()`."},
    {kText, "java_hash() -> i32", "Java's `String.hashCode`."},
    {kText, "interned() -> String", "The text as a string that shares one copy, never freed, with every other interned string of the same text."},
    {kText, "as_ptr() -> *const u8", "A pointer to the first byte, for `unsafe` code."},
    {kString, "push(r: rune)", "Adds the rune `r`, as UTF-8."},
    {kString, "push_str(t: str)", "Adds the text `t`."},
    {kString, "clear()", "Removes all the text, keeping the memory."},
    {kString, "truncate(n: usize)", "Keeps the first `n` bytes, and the memory. Panics if byte `n` is inside a rune."},
    {kString, "reserve(n: usize)", "Makes room for `n` more bytes, so the next pushes don't allocate."},

    // Lists, arrays and the other sequences.
    {kGrows, "capacity() -> usize", "How many fit before it must grow."},
    {kGrows, "reserve(n: usize)", "Makes room for `n` more, so the next ones don't allocate."},
    {kGrows, "clear()", "Frees everything in it, keeping the memory."},
    {kLists, "push(x: T)", "Adds `x` at the end."},
    {kLists, "pop() -> T?", "Removes the last element and gives it, or `none` when the list is empty."},
    {kLists, "insert(i: usize, x: T)", "Puts `x` at index `i`, moving the rest up. `i` can be `len()`, which is the end."},
    {kLists, "remove(i: usize) -> T", "Removes the element at `i` and gives it, moving the rest down."},
    {kLists, "swap_remove(i: usize) -> T", "Removes the element at `i` and gives it, putting the last element in its place. Faster than `remove`, but changes the order."},
    {kLists, "truncate(n: usize)", "Keeps the first `n` elements and frees the rest."},
    {kLists | kArray, "swap(i: usize, j: usize)", "Swaps two elements."},
    {kLists | kArray | kHeap | kDeque, "contains(x: T) -> bool", "Whether an element `== x`."},
    {kLists | kArray, "sort()", "Puts the elements in order, from least to greatest. They need `Order`."},
    {kList, "extend(ys: List<T>)", "Adds a copy of each element of the list or array `ys` at the end, growing once."},
    {kSequence, "reverse()", "Puts the elements in the opposite order, in place."},
    {kSequence, "sum() -> T", "The numbers added up."},
    {kSequence, "min() -> T?", "A copy of the least element, or `none` when there are none."},
    {kSequence, "max() -> T?", "A copy of the greatest element, or `none` when there are none."},
    {kSequence, "map(f: Fn(T) -> R) -> List<R>", "A new list of what the closure gives back for each element."},
    {kSequence, "filter(f: Fn(T) -> bool) -> List<T>", "A new list of copies of the elements the closure gives `true` for."},
    {kList, "retain(f: Fn(T) -> bool)", "Keeps the elements the closure gives `true` for, in order, and frees the rest."},
    {kSequence, "any(f: Fn(T) -> bool) -> bool", "Whether the closure gives `true` for any element."},
    {kSequence, "all(f: Fn(T) -> bool) -> bool", "Whether the closure gives `true` for every element."},
    {kSequence, "count(f: Fn(T) -> bool) -> usize", "How many elements the closure gives `true` for."},
    {kSequence, "find(f: Fn(T) -> bool) -> T?", "A copy of the first element the closure gives `true` for, or `none`."},
    {kSequence, "position(f: Fn(T) -> bool) -> usize?", "The index of the first element the closure gives `true` for, or `none`."},
    {kSequence, "sort_by(f: Fn(T, T) -> Ordering)", "Sorts by what the closure gives back, as `|a, b| a.cmp(b)` does."},
    {kSequence, "sort_by_key(f: Fn(T) -> K)", "Sorts by the key the closure gives back."},
    {kSequence | kDeque, "enumerate()", "Goes over each index and element in a `for` loop: `for (i, x) in xs.enumerate()`."},
    {kSequence | kDeque, "rev()", "Goes over the elements from the last to the first in a `for` loop."},
    {kSequence | kDeque, "zip(ys)", "Goes over the elements beside those of `ys` in a `for` loop: `for (x, y) in xs.zip(ys)`."},
    {kTextList, "join(t: str) -> String", "The strings as one, with `t` between them."},
    {kArray | kArenaList, "to_list() -> List<T>", "A list of copies of the elements."},
    {kLists | kArray, "as_ptr() -> *const T", "A pointer to the first element, for `unsafe` code."},
    {kLists | kArray, "as_mut_ptr() -> *T", "A pointer to the first element that can write, for `unsafe` code."},
    {kLists, "set_len(n: usize)", "Sets the length without making or freeing elements. Needs `unsafe`."},

    // `PriorityQueue`.
    {kHeap, "push(x: T)", "Adds `x`."},
    {kHeap, "pop() -> T?", "Removes the least element and gives it, or `none` when it's empty."},
    {kHeap, "peek() -> T?", "A copy of the least element, or `none` when it's empty."},
    {kHeap, "remove(x: T) -> bool", "Removes an element `== x`, and says whether there was one."},
    {kHeap, "remove_marked(marks: List<bool>)", "Removes the elements whose place in a loop is marked `true`."},

    // `Deque`.
    {kDeque, "push_last(x: T)", "Adds `x` at the end."},
    {kDeque, "push_first(x: T)", "Adds `x` before the first element."},
    {kDeque, "pop_first() -> T?", "Removes the first element and gives it, or `none` when it's empty."},
    {kDeque, "pop_last() -> T?", "Removes the last element and gives it, or `none` when it's empty."},
    {kDeque, "first() -> T?", "A copy of the first element, or `none`."},
    {kDeque, "last() -> T?", "A copy of the last element, or `none`."},

    // Maps and sets.
    {kMap, "insert(k: K, v: V)", "Adds `k` with the value `v`, or replaces its value if `k` is there."},
    {kMap, "remove(k: K) -> V?", "Removes `k` and gives its value, or `none` if it isn't there."},
    {kMap, "contains(k: K) -> bool", "Whether `k` is there."},
    {kMap, "get(k: K) -> V?", "A copy of `k`'s value, or `none`. The values must be `Copy`."},
    {kMap, "find(k: K)", "`k`'s value where it is, for `if let v = m.find(k)`, `while let` and `let ... else` to match."},
    {kMap, "values()", "Goes over the values in a `for` loop: `for v in m.values()`, or `for v in mut m.values()` to change them."},
    {kSet, "insert(x: T)", "Adds `x`."},
    {kSet, "remove(x: T)", "Removes `x`."},
    {kSet, "contains(x: T) -> bool", "Whether `x` is there."},
    {kTable, "clear()", "Frees every key and value, keeping the memory."},
    {kMap, "compute_if_absent(k: K, v: V) -> bool", "Adds `k` with `v` if it isn't there, and says whether it did."},
    {kJava, "keep_order()", "Loops go in the order the keys went in from now on."},
    {kJava, "forget_order()", "Loops go in Java's order again."},
    {kJava, "keeps_order() -> bool", "Whether loops go in the order the keys went in."},
    {kFastutil, "trim()", "Shrinks the table to the smallest that holds its keys."},
    {kFastutil, "remove_marked(marks: List<bool>) -> List<usize>", "Removes the keys whose place in a loop is marked `true`."},
    {kLinked | kSorted, "first() -> K?", "A copy of the first key, or `none`."},
    {kLinked | kSorted, "last() -> K?", "A copy of the last key, or `none`."},
    {kLinked | kSorted, "pop_first()", "Removes the first key and gives it, with its value in a map, or `none`."},
    {kLinked | kSorted, "pop_last()", "Removes the last key and gives it, with its value in a map, or `none`."},
    {kLinked, "move_to_first(k: K) -> bool", "Moves `k` to the start, and says whether it was there."},
    {kLinked, "move_to_last(k: K) -> bool", "Moves `k` to the end, and says whether it was there."},
    {kLinked, "insert_first(k: K)", "Puts a key at the start, with its value in a map, moving it if it's there already."},
    {kLinked, "insert_last(k: K)", "Puts a key at the end, with its value in a map, moving it if it's there already."},
    {kSorted, "floor(k: K) -> K?", "The greatest key that's at most `k`."},
    {kSorted, "ceiling(k: K) -> K?", "The least key that's at least `k`."},
    {kSorted, "lower(k: K) -> K?", "The greatest key less than `k`."},
    {kSorted, "higher(k: K) -> K?", "The least key greater than `k`."},
    {kSorted, "range(r)", "Goes over the keys in a range in a `for` loop: `for k in m.range(a..b)`."},

    // `SlotMap` and `Handle`.
    {kSlotMap, "insert(v: T) -> Handle<T>", "Puts `v` in and gives its handle."},
    {kSlotMap, "remove(h: Handle<T>) -> T?", "Takes out the value `h` reaches and gives it, or `none`. `h` goes stale."},
    {kSlotMap, "contains(h: Handle<T>) -> bool", "Whether `h` reaches a value."},
    {kSlotMap, "get(h: Handle<T>) -> T?", "A copy of the value `h` reaches, or `none`. The values must be `Copy`."},
    {kSlotMap, "find(h: Handle<T>)", "The value `h` reaches where it is, for `if let v = m.find(h)`."},
    {kSlotMap, "handles() -> List<Handle<T>>", "A list of the handles of its values, in slot order."},
    {kHandle, "index() -> u32", "Its slot's index."},
    {kHandle, "generation() -> u32", "Its slot's generation."},

    {kOptional, "map(f: Fn(T) -> R) -> R?", "What the closure gives back for the value, or `none`."},
    {kOptional, "take() -> T?", "Moves the optional out whole, and leaves `none`."},
    {kOptional, "replace(x: T) -> T?", "Moves the optional out whole, and leaves `some(x)`."},

    // Numbers.
    {kSigned | kFloat, "abs() -> Self", "The absolute value."},
    {kNumber, "min(y: Self) -> Self", "The smaller of the two."},
    {kNumber, "max(y: Self) -> Self", "The larger of the two."},
    {kNumber | kChar | kText, "cmp(y: Self) -> Ordering", "Which comes first, as an `Ordering`."},
    {kInt, "wrapping_add(y: Self) -> Self", "The same as `+`, saying that wrapping is meant."},
    {kInt, "wrapping_sub(y: Self) -> Self", "The same as `-`, saying that wrapping is meant."},
    {kInt, "wrapping_mul(y: Self) -> Self", "The same as `*`, saying that wrapping is meant."},
    {kInt, "checked_add(y: Self) -> Self?", "The sum, or `none` if it doesn't fit the type."},
    {kInt, "checked_sub(y: Self) -> Self?", "The difference, or `none` if it doesn't fit the type."},
    {kInt, "checked_mul(y: Self) -> Self?", "The product, or `none` if it doesn't fit the type."},
    {kInt, "checked_div(y: Self) -> Self?", "The quotient, or `none` when `y` is 0 or it doesn't fit."},
    {kInt, "checked_rem(y: Self) -> Self?", "The remainder, or `none` when `y` is 0."},
    {kInt, "saturating_add(y: Self) -> Self", "The sum, clamped to the type's range."},
    {kInt, "saturating_sub(y: Self) -> Self", "The difference, clamped to the type's range."},
    {kInt, "saturating_mul(y: Self) -> Self", "The product, clamped to the type's range."},
    {kSigned, "floor_div(y: Self) -> Self", "The quotient rounded down: Java's `Math.floorDiv`."},
    {kSigned, "floor_mod(y: Self) -> Self", "The remainder with `y`'s sign: Java's `Math.floorMod`."},
    {kInt, "rotate_left(n: i32) -> Self", "The bits rotated left by `n`."},
    {kInt, "rotate_right(n: i32) -> Self", "The bits rotated right by `n`."},
    {kInt, "trailing_zeros() -> i32", "How many 0 bits are below the lowest 1 bit."},
    {kInt, "leading_zeros() -> i32", "How many 0 bits are above the highest 1 bit."},
    {kInt, "count_ones() -> i32", "How many bits are 1."},
    {kUnsigned, "widening_mul(y: Self) -> (Self, Self)", "The whole product, as its low and high halves."},
    {kFloat, "sqrt() -> Self", "The square root, correctly rounded."},
    {kFloat, "floor() -> Self", "Rounded down to an integer value, still a float."},
    {kFloat, "ceil() -> Self", "Rounded up to an integer value, still a float."},
    {kFloat, "rint() -> Self", "Rounded to the nearest integer value, halves to the even one."},
    {kFloat, "mul_add(a: Self, b: Self) -> Self", "`x * a + b`, rounded once."},
    {kFloat, "is_nan() -> bool", "Whether it's NaN."},
    {kFloat, "is_finite() -> bool", "Whether it's neither infinite nor NaN."},
    {kFloat, "is_infinite() -> bool", "Whether it's `INFINITY` or `NEG_INFINITY`."},
    {kFloat, "total_cmp(y: Self) -> Ordering", "Java's `Double.compare`: `-0.0` before `0.0`, and NaN after everything."},
    {kFloat, "to_bits()", "The IEEE 754 bits, a `u64` for `f64` and a `u32` for `f32`."},
    {kUsize, "to_ptr<T>() -> *T", "The pointer at this address. Needs `unsafe`."},
    {kUsize, "to_fn<F>() -> F", "The C function at this address. Needs `unsafe`."},

    // Memory, threads and libraries.
    {kArena, "list<T>() -> ArenaList<T>", "An empty list that takes its memory from the arena, in a `let` of its own."},
    {kArena, "reset()", "Frees everything taken from the arena, at once."},
    {kArena, "used() -> usize", "The bytes taken since it was made or last reset."},
    {kSender, "send(x: T)", "Moves `x` into the queue."},
    {kReceiver, "next() -> T?", "The next message, or `none` if there isn't one yet."},
    {kReceiver, "wait() -> T?", "Waits for the next message, or gives `none` once the queue is closed and empty."},
    {kReceiver, "wait_for(nanos: u64) -> T?", "Waits for a message for at most `nanos` nanoseconds. Needs `unsafe`."},
    {kReceiver, "sender() -> Sender<T>", "An end that sends to this queue."},
    {kSender | kReceiver, "share() -> Self", "Another end of the same queue."},
    {kSender | kReceiver, "close()", "Closes the queue."},
    {kThread, "join()", "Waits for the thread to finish."},
    {kLibrary, "find<F>(name: str) -> F ! LibraryError", "The function the library exports as `name`, a `fn(...)`."},
    {kLibrary, "has(name: str) -> bool", "Whether the library exports `name`."},
    {kLibrary, "close()", "Unloads the library."},
    {kBox, "into_ptr() -> *T", "The box's value as a pointer C can hold, until `p.to_box()` takes it back."},

    // Pointers.
    {kPointer, "read() -> T", "The value it points at. `T` must be `Copy`."},
    {kPointer, "read_at(i: usize) -> T", "The `i`-th element from it."},
    {kPointer, "add(n: usize) -> Self", "A pointer `n` elements further on."},
    {kPointer, "is_null() -> bool", "Whether it's null."},
    {kPointer, "addr() -> usize", "Its address."},
    {kPointer, "cast<U>() -> *U", "The same address as a pointer to a `U`."},
    {kPointer, "to_fn<F>() -> F", "The same address as a C function."},
    {kPointer, "atomic_load_relaxed() -> T", "An atomic load, relaxed."},
    {kPointer, "atomic_load_acquire() -> T", "An atomic load, acquire."},
    {kPointer, "atomic_load_seq_cst() -> T", "An atomic load, sequentially consistent."},
    {kMutPointer, "write(v: T)", "Stores `v` where it points."},
    {kMutPointer, "write_at(i: usize, v: T)", "Stores `v` in the `i`-th element from it."},
    {kMutPointer, "copy_from(src: *const T, n: usize)", "Copies `n` elements that don't overlap, as C's `memcpy`."},
    {kMutPointer, "copy_overlapping(src: *const T, n: usize)", "Copies `n` elements that can overlap, as C's `memmove`."},
    {kMutPointer, "zero(n: usize)", "Fills `n` elements with zeros."},
    {kMutPointer, "to_box() -> Box<T>", "Takes back the box `into_ptr` gave."},
    {kMutPointer, "atomic_store_relaxed(v: T)", "An atomic store, relaxed."},
    {kMutPointer, "atomic_store_release(v: T)", "An atomic store, release."},
    {kMutPointer, "atomic_store_seq_cst(v: T)", "An atomic store, sequentially consistent."},
    {kMutPointer, "atomic_exchange_acq_rel(v: T) -> T", "Stores `v`, acquire and release, and gives the value before."},
    {kMutPointer, "atomic_cas_acq_rel(expected: T, desired: T) -> bool", "Compare and swap, and whether it swapped."},
    {kMutPointer, "atomic_cas_seen_acq_rel(expected: T, desired: T) -> T", "Compare and swap, and the value it found."},
    {kMutPointer, "atomic_fetch_add_relaxed(v: T) -> T", "Adds `v`, relaxed, and gives the value before."},
    {kMutPointer, "atomic_fetch_add_acq_rel(v: T) -> T", "Adds `v`, acquire and release, and gives the value before."},
    {kMutPointer, "atomic_fetch_sub_relaxed(v: T) -> T", "Takes `v` away, relaxed, and gives the value before."},
    {kMutPointer, "atomic_fetch_sub_acq_rel(v: T) -> T", "Takes `v` away, acquire and release, and gives the value before."},
    {kMutPointer, "atomic_fetch_or_acq_rel(v: T) -> T", "Bitwise OR with `v`, acquire and release, and gives the value before."},
    {kMutPointer, "atomic_fetch_and_acq_rel(v: T) -> T", "Bitwise AND with `v`, acquire and release, and gives the value before."},
};

constexpr Row kStatics[] = {
    {kInt, "MIN: Self", "The least value."},
    {kNumber, "MAX: Self", "The greatest value."},
    {kFloat, "MIN_POSITIVE: Self", "The least positive normal value."},
    {kFloat, "INFINITY: Self", "Infinity."},
    {kFloat, "NEG_INFINITY: Self", "Negative infinity."},
    {kFloat, "NAN: Self", "Not a number. Test for it with `is_nan()`."},
    {kNumber, "parse(s: str) -> Self?", "The number `s` writes, or `none`."},
    {kInt, "parse_radix(s: str, radix: i32) -> Self?", "The integer `s` writes in a base from 2 to 36, or `none`."},
    {kInt | kChar, "try_from(x) -> Self?", "`x` as this type, or `none` if it doesn't fit."},
    {kInt | kChar, "wrap(x) -> Self", "`x` as this type, keeping the low bits."},
    {kInt, "saturate(x) -> Self", "`x` as this type, clamped to its range."},
    {kInt, "round(x) -> Self", "The float `x` rounded to the nearest integer."},
    {kFloat, "nearest(x) -> Self", "The value of this type nearest `x`."},
    {kFloat, "from_bits(b) -> Self", "The float whose IEEE 754 bits are `b`."},
    {kThread, "spawn(task: Task) -> Thread", "Moves `task` to a new thread, which calls its `run()`. Needs `unsafe`."},
    {kLibrary, "open(path: str) -> Library ! LibraryError", "Loads a library `calx build --lib` built. Needs `unsafe`."},
    {kString, "from_utf8(bytes: List<u8>) -> String?", "The bytes as a string, or `none` if they aren't UTF-8. It takes the list's memory."},
};

std::uint32_t kinds_of(const Type* t) {
    std::uint32_t k = 0;
    switch (t->kind) {
        case TypeKind::str: return kStr | kCopy;
        case TypeKind::string: return kString | kCopy;
        case TypeKind::list:
            if (t->boxed) return t->shared ? kCopy : kBox | kCopy;
            if (t->heap) return kHeap | kCopy;
            k = t->arena_list ? kArenaList : kList | kCopy;
            break;
        case TypeKind::array: k = kArray | kCopy; break;
        case TypeKind::deque: return kDeque | kCopy;
        case TypeKind::map:
        case TypeKind::set:
            k = (t->kind == TypeKind::map ? kMap : kSet) | kCopy;
            if (t->table == TableKind::java) k |= kJava;
            if (t->table == TableKind::fastutil) k |= kFastutil;
            if (t->table == TableKind::linked) k |= kLinked;
            if (t->table == TableKind::sorted) k |= kSorted;
            return k;
        case TypeKind::slot_map: return kSlotMap | kCopy;
        case TypeKind::handle: return kHandle;
        case TypeKind::optional: return kOptional | kCopy;
        case TypeKind::int_: return kInt | (t->is_signed ? kSigned : t->is_usize ? kUsize : kUnsigned);
        case TypeKind::float_: return kFloat;
        case TypeKind::char_:
        case TypeKind::rune: return kChar;
        case TypeKind::arena: return kArena;
        case TypeKind::sender: return kSender;
        case TypeKind::receiver: return kReceiver;
        case TypeKind::thread: return kThread;
        case TypeKind::library: return kLibrary;
        case TypeKind::pointer: return kPointer | (t->is_const ? 0 : kMutPointer);
        case TypeKind::struct_:
        case TypeKind::enum_: return t->is_result ? 0 : kCopy;
        case TypeKind::dyn:
        case TypeKind::tuple: return kCopy;
        case TypeKind::param: return t->copy_bound ? kCopy : 0;
        default: return 0;
    }
    if (!t->arena_list && t->elem && (t->elem->kind == TypeKind::str || t->elem->kind == TypeKind::string)) k |= kTextList;
    return k;
}

// Rows whose words cover more than one table, which only some of them have.
bool has(const Type* t, std::string_view name) {
    if (t->kind == TypeKind::map || t->kind == TypeKind::set) {
        if (name == "compute_if_absent") return t->table == TableKind::java;
    }
    return true;
}

bool ident(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }

BuiltinName named(std::string_view signature, std::string_view doc) {
    std::size_t n = 0;
    while (n < signature.size() && ident(signature[n])) n++;
    return {signature.substr(0, n), signature, doc};
}

}  // namespace

std::vector<BuiltinName> builtin_members(const Type* t, bool on_type) {
    std::vector<BuiltinName> out;
    std::uint32_t kinds = kinds_of(t);
    auto take = [&](const Row& r) {
        if (!(r.types & kinds)) return;
        BuiltinName b = named(r.signature, r.doc);
        if (has(t, b.name)) out.push_back(b);
    };
    if (on_type) {
        for (const Row& r : kStatics) take(r);
        return out;
    }
    for (const Row& r : kMethods) take(r);
    // The tables that make room and count it, which isn't all of them.
    if (t->kind == TypeKind::map || t->kind == TypeKind::set) {
        if (t->table != TableKind::sorted) out.push_back(named("reserve(n: usize)", "Makes room for `n` more keys, so the next inserts don't grow the table."));
        if (t->table == TableKind::native || t->table == TableKind::linked) {
            out.push_back(named("capacity() -> usize", "How many keys fit before it must grow."));
        }
    }
    return out;
}

const std::vector<BuiltinName>& builtin_functions() {
    static const std::vector<BuiltinName> all = {
        named("println(text: str)", "Prints a line: `println(\"{name} is {age}\")`."),
        named("print(text: str)", "Prints text without ending the line."),
        named("eprintln(text: str)", "Prints a line to standard error."),
        named("eprint(text: str)", "Prints text to standard error without ending the line."),
        named("panic(message: str) -> never", "Stops the program with a message and a stack trace."),
        named("assert(condition: bool, message: str)", "Panics if `condition` is `false`. The message can be left out."),
        named("caller() -> Caller", "Where the function that calls this was called from, in a function marked `@track_caller`."),
        named("embed(path: str)", "The bytes of a file, put in the program as it's built, for a constant."),
        named("addr_of(place)", "A pointer to a place, for `unsafe` code."),
        named("null_ptr()", "A null pointer, for `unsafe` code."),
        named("some(x)", "An optional that holds `x`."),
        named("ok(x)", "In a pattern: the value of a call that didn't fail."),
        named("err(e)", "In a pattern: the error of a call that failed."),
    };
    return all;
}

const std::vector<BuiltinName>& builtin_types() {
    static const std::vector<BuiltinName> all = {
        named("i8", "A signed 8-bit integer."), named("i16", "A signed 16-bit integer."),
        named("i32", "A signed 32-bit integer, the type of a literal without another."), named("i64", "A signed 64-bit integer."),
        named("u8", "An unsigned 8-bit integer: a byte."), named("u16", "An unsigned 16-bit integer."),
        named("u32", "An unsigned 32-bit integer."), named("u64", "An unsigned 64-bit integer."),
        named("usize", "An unsigned integer as wide as an address: lengths and indexes."), named("f32", "A 32-bit float."),
        named("f64", "A 64-bit float."), named("bool", "`true` or `false`."), named("char", "A UTF-16 code unit: Java's `char`."),
        named("rune", "A Unicode scalar value."), named("str", "Text it doesn't own: a view of UTF-8 bytes, such as a literal."),
        named("String", "Text it owns, as UTF-8, which can grow."), named("List", "`List<T>`: a growable array that owns its elements."),
        named("Map", "`Map<K, V>`: a hash table of keys to values."), named("Set", "`Set<T>`: a hash table of values."),
        named("Deque", "`Deque<T>`: elements added to and taken from both ends."),
        named("PriorityQueue", "`PriorityQueue<T>`: the least element comes out first."),
        named("SlotMap", "`SlotMap<T>`: values reached by handles that go stale once the value is removed."),
        named("Handle", "`Handle<T>`: reaches a value in a `SlotMap<T>`."),
        named("SortedMap", "`SortedMap<K, V>`: a map in the order of its keys."),
        named("SortedSet", "`SortedSet<T>`: a set in order."),
        named("LinkedMap", "`LinkedMap<K, V>`: a map in the order its keys went in."),
        named("LinkedSet", "`LinkedSet<T>`: a set in the order its values went in."),
        named("JavaHashMap", "`JavaHashMap<K, V>`: a map in the order of Java's `HashMap`."),
        named("JavaHashSet", "`JavaHashSet<T>`: a set in the order of Java's `HashSet`."),
        named("OpenHashMap", "`OpenHashMap<K, V>`: a map in the order of fastutil's open hash maps."),
        named("OpenHashSet", "`OpenHashSet<T>`: a set in the order of fastutil's open hash sets."),
        named("Box", "`Box<T>`: a value on the heap with one owner."),
        named("Shared", "`Shared<T>`: a value on the heap with several owners, which can't change."),
        named("Arena", "Memory for many lists that's freed all at once."),
        named("ArenaList", "`ArenaList<T>`: a list whose memory is an arena's."),
        named("Sender", "`Sender<T>`: the end of a queue between threads that adds messages."),
        named("Receiver", "`Receiver<T>`: the end of a queue between threads that takes messages."),
        named("Thread", "A thread `Thread.spawn` started."), named("Library", "A library the program opened while it runs."),
        named("Ordering", "What `cmp` gives: `Less`, `Equal` or `Greater`."), named("Self", "The type an `impl` is for."),
        named("Copy", "A bound: a type copied by an assignment, as numbers are, with nothing to free."),
        named("Send", "A bound: a type that can go to another thread."),
    };
    return all;
}

std::string builtin_signature(std::string_view signature, const Type* t) {
    const Type* key = t->kind == TypeKind::map ? t->key : t->kind == TypeKind::set ? t->elem : nullptr;
    std::string out;
    for (std::size_t i = 0; i < signature.size();) {
        if (!ident(signature[i])) {
            out += signature[i++];
            continue;
        }
        std::size_t j = i;
        while (j < signature.size() && ident(signature[j])) j++;
        std::string_view word = signature.substr(i, j - i);
        const Type* is = word == "Self"                          ? t
                         : word == "K" && key                    ? key
                         : (word == "T" || word == "V") && t->elem ? t->elem
                                                                 : nullptr;
        out += is ? is->name : word;
        i = j;
    }
    return out;
}

}  // namespace calx
