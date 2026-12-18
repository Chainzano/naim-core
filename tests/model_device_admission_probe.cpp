#include "naim/host/app/hostd_model_device_admission.h"

#include <exception>
#include <iostream>
#include <string_view>

#include "naim/planning/compose_renderer.h"

int main(int argc, char** argv) {
  if (argc != 3 && argc != 4) return 2;
  try {
    naim::NodeComposePlan plan;
    plan.plane_name = "synthetic-device-admission";
    plan.node_name = "local-fixture";
    naim::ComposeService model;
    model.name = "synthetic-model";
    model.image = "synthetic/no-model:fixture";
    const bool voice = argc == 4 && std::string_view(argv[3]) == "voice";
    const bool ordinary = argc == 4 && std::string_view(argv[3]) == "ordinary";
    if (argc == 4 && !voice && !ordinary) return 2;
    model.inference_component = voice || ordinary ? naim::InferenceComponent::None
                                                : naim::InferenceComponent::Model;
    if (voice) model.voice_maker_component = naim::VoiceMakerComponent::Model;
    model.gpu_backend = argv[1];
    model.gpu_devices = {argv[2]};
    // Caller data must not survive the local host admission.
    model.device_group_ids = {0, 10002};
    plan.services.push_back(model);
    std::cout << naim::RenderComposeYaml(naim::hostd::HostdModelDeviceAdmission{}.Admit(plan));
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
