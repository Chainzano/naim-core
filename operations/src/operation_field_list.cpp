#include "naim/operations/operation_field_list.h"

#include <algorithm>
#include <iterator>

namespace naim::operations {

std::vector<OperationField> OperationFieldList::Join(std::vector<OperationField> shared,
                                                     std::vector<OperationField> own) {
  std::ranges::move(own, std::back_inserter(shared));
  return shared;
}

}  // namespace naim::operations
