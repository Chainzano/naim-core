#include "naim/execution/process_session.h"
#include "naim/execution/detail/process_transport.h"
#include <stdexcept>

namespace naim::execution {
#if defined(_WIN32)
std::unique_ptr<ProcessTransport>
detail::make_native_process_transport(const ProcessLaunch &,
                                      ProcessOutputObserver) {
  throw std::runtime_error(
      "Native Windows process execution is not available in this build");
}
#endif
ProcessSession::ProcessSession(const ProcessLaunch &launch,
                               OutputObserver observer) {
  if (launch.transport_factory)
    transport_ = launch.transport_factory(launch, std::move(observer));
  else
    transport_ =
        detail::make_native_process_transport(launch, std::move(observer));
  if (!transport_)
    throw std::runtime_error(
        "The admitted process provider returned no transport");
}
ProcessSession::~ProcessSession() = default;
ProcessState ProcessSession::State() const { return transport_->State(); }
ProcessState ProcessSession::Wait(std::chrono::milliseconds timeout) {
  return transport_->Wait(timeout);
}
ProcessOutputSlice ProcessSession::Read(std::uint64_t offset,
                                        std::size_t count) {
  return transport_->Read(offset, count);
}
std::size_t ProcessSession::Write(std::string_view bytes,
                                  std::chrono::milliseconds timeout) {
  return transport_->Write(bytes, timeout);
}
void ProcessSession::CloseInput() { transport_->CloseInput(); }
void ProcessSession::Resize(unsigned short rows, unsigned short columns) {
  transport_->Resize(rows, columns);
}
void ProcessSession::Terminate() { transport_->Terminate(); }
} // namespace naim::execution
