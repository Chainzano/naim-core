#include "naim/client/sign_in.h"

#include <utility>

#include "naim/client/client_request_error.h"
#include "naim/client/sha256.h"
#include "naim/client/client_transport_error.h"
#include "naim/operations/route_table.h"

namespace naim::client {

SignIn::SignIn(const std::string& address, ClientOptions options)
    : address_(address), transport_(address_, std::move(options)) {}

ClientResponse SignIn::Run(const std::string& username, SshSigner& signer) const {
  constexpr auto kPurpose = "naim-cli-auth";
  const auto challenge = Send("sign-in.cli.challenge",
                              {{"username", username}, {"fingerprint", signer.Fingerprint()}});
  if (!challenge.Succeeded()) {
    return challenge;
  }
  const auto answer = challenge.Json();
  if (!answer.contains("message") || !answer.at("message").is_string() ||
      !answer.contains("challenge_id")) {
    throw ClientTransportError("The controller gave a wrong answer to the sign-in.");
  }
  const auto message = answer.at("message").get<std::string>();
  // A controller could send the message of another one, to sign in there as
  // this user.
  if (!message.starts_with(std::string(kPurpose) + "\n" + address_.Host() + "\n" + username +
                           "\n")) {
    throw ClientRequestError(
        "The message of the controller is for another host or user, so it gets no signature. Use "
        "the address that the controller has behind its proxy.");
  }
  return Send("sign-in.cli.verify", {{"challenge_id", answer.at("challenge_id")},
                                     {"signature", signer.Sign(message, kPurpose)}});
}

ClientResponse SignIn::Register(const std::string& username, const std::string& invite_token,
                                const std::string& public_key, SshSigner& signer) const {
  if (!address_.Url("").starts_with("https://") && address_.Host() != "localhost" &&
      address_.Host() != "127.0.0.1" && address_.Host() != "::1") {
    throw ClientRequestError("Use HTTPS or a local loopback address for registration.");
  }
  constexpr auto purpose = "naim-ssh-register";
  const auto challenge = Send("sign-in.ssh.register.begin",
                              {{"username", username}, {"invite_token", invite_token},
                               {"public_key", public_key}});
  if (!challenge.Succeeded()) {
    return challenge;
  }
  const auto answer = challenge.Json();
  if (!answer.contains("challenge_id") || !answer.at("challenge_id").is_string() ||
      !answer.contains("message") || !answer.at("message").is_string()) {
    throw ClientTransportError("The controller returned an invalid registration challenge.");
  }
  const auto id = answer.at("challenge_id").get<std::string>();
  const auto message = std::string(purpose) + "\n" + address_.Host() + "\n" + username + "\n" +
                       signer.Fingerprint() + "\n" + Sha256::Of(invite_token) + "\n" + id + "\n";
  if (id.empty() || answer.at("message") != message) {
    throw ClientRequestError("The registration challenge does not match this request.");
  }
  return Send("sign-in.ssh.register.finish",
              {{"challenge_id", id}, {"signature", signer.Sign(message, purpose)}});
}

ClientResponse SignIn::Send(const std::string& route, const nlohmann::json& body) const {
  const auto* found = operations::RouteTable::Instance().Find(route);
  return transport_.Send({.method = found->method, .target = found->path, .body = body.dump()}, {});
}

}  // namespace naim::client
