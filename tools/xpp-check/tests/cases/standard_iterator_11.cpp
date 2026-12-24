// expect: what the standard library does with 'Iterator'
#include "support.h"

#include <iterator>
#include <string>

int hits = 0;
struct Iterator {
  typedef std::input_iterator_tag iterator_category;
  typedef char                    value_type;
  typedef long                    difference_type;
  typedef const char             *pointer;
  typedef char                    reference;

  int left;

  char operator*() const {
    ++hits;
    return 'a';
  }
  Iterator &operator++() {
    --left;
    return *this;
  }
  Iterator operator++(int) {
    Iterator copy = *this;
    --left;
    return copy;
  }
  bool operator==(const Iterator &other) const {
    return left == other.left;
  }
  bool operator!=(const Iterator &other) const {
    return left != other.left;
  }
};
void task() {
  std::string text(Iterator{1}, Iterator{0});
}

void submit(demo::Runtime &runtime) {
  runtime.spawn_migratable(task);
}
