#include "naim/http/invalid_json_body.h"

namespace naim::controller {

InvalidJsonBody::InvalidJsonBody()
    : std::invalid_argument("request body is not valid JSON") {}

}  // namespace naim::controller
