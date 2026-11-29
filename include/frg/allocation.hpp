#ifndef FRG_ALLOCATION_HPP
#define FRG_ALLOCATION_HPP

#include <new>
#include <utility>

#include <frg/macros.hpp>
#include <frg/safe_int.hpp>

#include <stddef.h>

namespace frg FRG_VISIBILITY {

template<typename T, typename Allocator, typename... Args>
T *construct(Allocator &allocator, Args &&... args) {
	void *pointer = allocator.allocate(sizeof(T));
	return new(pointer) T(std::forward<Args>(args)...);
}
template<typename T, typename Allocator, typename... Args>
T *construct_n(Allocator &allocator, size_t n, Args &&... args) {
	size_t bytes;
	if(!(safe_int<size_t>{n} * sizeof(T)).into(bytes))
		FRG_ASSERT(!"construct_n() size overflows size_t");
	T *pointer = (T *)allocator.allocate(bytes);
	for(size_t i = 0; i < n; i++)
		new(&pointer[i]) T(std::forward<Args>(args)...);
	return pointer;
}

template<typename T, typename Allocator>
void destruct(Allocator &allocator, T *pointer) {
	if(!pointer)
		return;
	pointer->~T();
	allocator.deallocate(pointer, sizeof(T));
}

template<typename T, typename Allocator>
void destruct_n(Allocator &allocator, T *pointer, size_t n) {
	if(!pointer)
		return;
	for(size_t i = 0; i < n; i++)
		pointer[i].~T();
	allocator.deallocate(pointer, sizeof(T) * n);
}

template<typename Allocator>
struct destruct_with_allocator {
	destruct_with_allocator(Allocator allocator)
	: allocator_{std::move(allocator)} { }

	template<typename X>
	void operator() (X *obj) {
		frg::destruct(allocator_, obj);
	}

private:
	Allocator allocator_;
};

template<typename Allocator>
struct unique_memory {
	friend constexpr void swap(unique_memory &a, unique_memory &b) {
		using std::swap;
		swap(a.pointer_, b.pointer_);
		swap(a.size_, b.size_);
		swap(a.allocator_, b.allocator_);
	}

	constexpr unique_memory()
	: pointer_{nullptr}, size_{0}, allocator_{} { }

	constexpr explicit unique_memory(Allocator allocator, size_t size)
	: size_{size}, allocator_{std::move(allocator)} {
		pointer_ = allocator_.allocate(size);
	}

	constexpr unique_memory(unique_memory &&other)
	: unique_memory{} {
		swap(*this, other);
	}

	unique_memory(const unique_memory &other) = delete;

	~unique_memory() {
		if(pointer_)
			allocator_.free(pointer_);
	}

	constexpr explicit operator bool () {
		return pointer_;
	}

	constexpr unique_memory &operator= (unique_memory other) {
		swap(*this, other);
		return *this;
	}

	constexpr void *data() const {
		return pointer_;
	}

	constexpr size_t size() const {
		return size_;
	}

private:
	void *pointer_;
	size_t size_;
	FRG_NO_UNIQUE_ADDRESS Allocator allocator_;
};

} // namespace frg

#endif // FRG_ALLOCATION_HPP
