#ifndef FRG_VECTOR_HPP
#define FRG_VECTOR_HPP

#include <utility>
#include <stddef.h>

#include <frg/macros.hpp>
#include <frg/safe_int.hpp>

namespace frg FRG_VISIBILITY {

template<typename T, typename Allocator>
class vector {
public:
	using value_type = T;
	using reference = value_type&;

	friend constexpr void swap(vector &a, vector &b) {
		using std::swap;
		swap(a._allocator, b._allocator);
		swap(a._elements, b._elements);
		swap(a._size, b._size);
		swap(a._capacity, b._capacity);
	}

	constexpr vector(Allocator allocator = Allocator());

	vector(const vector &other)
	: vector(other._allocator) {
		auto other_size = other.size();
		_ensure_capacity(other_size);
		for (size_t i = 0; i < other_size; i++)
			new (&_elements[i]) T(other[i]);
		_size = other_size;
	}

	constexpr vector(vector &&other)
	: vector(other._allocator) {
		swap(*this, other);
	}

	~vector();

	constexpr vector &operator= (vector other) {
		swap(*this, other);
		return *this;
	}

	T &push(const T &element);

	T &push(T &&element);

	T &push_back(const T &element) {
		return push(element);
	}

	T &push_back(T &&element) {
		return push(std::move(element));
	}

	template<typename... Args>
	T &emplace_back(Args &&... args);

	T pop();

	template<typename... Args>
	void resize(size_t new_size, Args &&... args);

	void clear() {
		for(size_t i = 0; i < _size; i++)
			_elements[i].~T();
		_size = 0;
	}

	constexpr void detach() {
		_size = 0;
		_capacity = 0;
		_elements = nullptr;
	}

	constexpr T *data() {
		return _elements;
	}

	constexpr const T *data() const {
		return _elements;
	}

	constexpr size_t size() const {
		return _size;
	}

	constexpr bool empty() const {
		return size() == 0;
	}

	constexpr T *begin() {
		return _elements;
	}

	constexpr const T *begin() const {
		return _elements;
	}

	constexpr T *end() {
		return _elements + _size;
	}

	constexpr const T *end() const {
		return _elements + _size;
	}

	constexpr T &front() {
		return _elements[0];
	}
	constexpr const T &front() const {
		return _elements[0];
	}

	constexpr T &back() {
		return _elements[_size - 1];
	}
	constexpr const T &back() const {
		return _elements[_size - 1];
	}

	constexpr const T &operator[] (size_t index) const {
		return _elements[index];
	}
	constexpr T &operator[] (size_t index) {
		return _elements[index];
	}

	constexpr bool operator==(const vector &other) const {
		if (other.size() != size())
			return false;

		for (size_t i = 0; i < size(); i++)
			if (other[i] != _elements[i])
				return false;

		return true;
	}

	constexpr bool operator!=(const vector &other) const {
		return !(other == *this);
	}

private:
	void _ensure_capacity(size_t capacity);

	Allocator _allocator;
	T *_elements;
	size_t _size;
	size_t _capacity;
};

template<typename T, typename Allocator>
constexpr vector<T, Allocator>::vector(Allocator allocator)
: _allocator{std::move(allocator)}, _elements{nullptr}, _size{0}, _capacity{0} { }

template<typename T, typename Allocator>
vector<T, Allocator>::~vector() {
	for(size_t i = 0; i < _size; i++)
		_elements[i].~T();
	_allocator.free(_elements);
}

template<typename T, typename Allocator>
T &vector<T, Allocator>::push(const T &element) {
	_ensure_capacity(_size + 1);
	T *pointer = new (&_elements[_size]) T(element);
	_size++;
	return *pointer;
}

template<typename T, typename Allocator>
T &vector<T, Allocator>::push(T &&element) {
	_ensure_capacity(_size + 1);
	T *pointer = new (&_elements[_size]) T(std::move(element));
	_size++;
	return *pointer;
}

template<typename T, typename Allocator>
template<typename... Args>
T &vector<T, Allocator>::emplace_back(Args &&... args) {
	_ensure_capacity(_size + 1);
	T *pointer = new(&_elements[_size]) T(std::forward<Args>(args)...);
	_size++;
	return *pointer;
}

template<typename T, typename Allocator>
template<typename... Args>
void vector<T, Allocator>::resize(size_t new_size, Args &&... args) {
	_ensure_capacity(new_size);
	if(new_size < _size) {
		for(size_t i = new_size; i < _size; i++)
			_elements[i].~T();
	}else{
		for(size_t i = _size; i < new_size; i++)
			new (&_elements[i]) T(std::forward<Args>(args)...);
	}
	_size = new_size;
}

template<typename T, typename Allocator>
void vector<T, Allocator>::_ensure_capacity(size_t capacity) {
	if(capacity <= _capacity)
		return;

	size_t new_capacity;
	size_t new_bytes;
	if(!(safe_int<size_t>{capacity} * 2).into(new_capacity)
			|| !(safe_int<size_t>{new_capacity} * sizeof(T)).into(new_bytes))
		FRG_ASSERT(!"vector capacity overflows size_t");
	T *new_array = (T *)_allocator.allocate(new_bytes);
	for(size_t i = 0; i < _size; i++)
		new (&new_array[i]) T(std::move(_elements[i]));

	for(size_t i = 0; i < _size; i++)
		_elements[i].~T();
	_allocator.free(_elements);

	_elements = new_array;
	_capacity = new_capacity;
}

template<typename T, typename Allocator>
T vector<T, Allocator>::pop() {
	_size--;
	T element = std::move(_elements[_size]);
	_elements[_size].~T();
	return element;
}

} // namespace frg

#endif // FRG_VECTOR_HPP
