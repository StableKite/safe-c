#include <memory>
#include <new>

struct Record {
  explicit Record(int value) : value(value) {}
  Record(const Record &) = delete;
  Record(Record &&) = delete;
  int value{};
};

Record by_value(int value) { return Record(value); }

#if !defined(CASE)
std::unique_ptr<Record> make_owned(int value) {
  return std::make_unique<Record>(value);
}
#elif CASE == 7
std::unique_ptr<Record> make_owned(int value) {
  return std::unique_ptr<Record>(new Record(by_value(value)));
}

std::unique_ptr<Record> local_owner() {
  std::unique_ptr<Record> owner{new Record(23)};
  return owner;
}
#elif CASE == 1
std::unique_ptr<Record> delayed_adoption() {
  auto *raw = new Record(23);
  return std::unique_ptr<Record>(raw);
}
#elif CASE == 2
std::unique_ptr<int[]> array_allocation() {
  return std::unique_ptr<int[]>(new int[2]);
}
#elif CASE == 3
struct Deleter {
  void operator()(Record *) const noexcept {}
};
std::unique_ptr<Record, Deleter> custom_deleter() {
  return std::unique_ptr<Record, Deleter>(new Record(23));
}
#elif CASE == 4
struct Base {
  virtual ~Base() = default;
};
struct Derived final : Base {};
std::unique_ptr<Base> different_element_type() {
  return std::unique_ptr<Base>(new Derived);
}
#elif CASE == 5
std::unique_ptr<Record> wraps_foreign_storage(void *storage) {
  return std::unique_ptr<Record>(::new (storage) Record(23));
}
#elif CASE == 6
struct Alternate {};
template <> struct std::default_delete<Alternate> {
  void operator()(Alternate *) const noexcept {}
};
std::unique_ptr<Alternate> specialized_deleter() {
  return std::unique_ptr<Alternate>(new Alternate);
}
#endif
