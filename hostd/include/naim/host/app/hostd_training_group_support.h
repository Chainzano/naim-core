#pragma once

#include <nlohmann/json_fwd.hpp>
#include <string>

namespace naim::hostd {

class HostdCommandSupport;

bool TrainingGroupsEnabled();
bool TrainingGroupsTlsEnabled();
std::string ResolveTrainingGroupImage(const nlohmann::json &job);
std::string TrainingGroupDockerOptions(const HostdCommandSupport &support,
                                       const nlohmann::json &job,
                                       const std::string &image);

}  // namespace naim::hostd
