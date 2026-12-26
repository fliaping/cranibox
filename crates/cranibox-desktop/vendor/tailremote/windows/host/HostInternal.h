#pragma once
#include "DirectNetwork.h"
#include "rtc/Session.h"
#include "Tailnet.h"
#include "transfer/Transfer.h"
#include "updater/Updater.h"
#include "TailHTTP.h"
#include "SmallContainers.h"
#include <functional>

namespace tv::host_detail {
using Req = http::Request;
using Res = http::Response;
struct Active { std::string owner, displayID, hostIP; bool direct = false; std::shared_ptr<Session> session; };
using SessionMap = tv::FlatMap<std::string, Active>;
using AuthFailures = tv::FlatMap<std::string, std::vector<std::chrono::steady_clock::time_point>>;
void reply(Res& res, const MutJsonDoc& body, int status = 200);
void replyEmpty(Res& res, int status = 200);
void replyError(Res& res, std::string_view msg, int status = 400);
void writeUpdateStatus(MutJsonVal out, const updater::RemoteSnapshot& s);
JsonDoc parseBody(const std::string& text);
std::string peerIP(const Req& req);
std::string directPeerIP(const Req& req);
bool isDirectCookieValid(const Req& req, const std::string& token);
void registerTailnetAuth(http::Server& server, const bool& test, const int& port,
                         const std::function<bool(const Req&)>& local, std::mutex& mutex, const Tailnet& net);
void registerDirectAuth(http::Server& srv, std::mutex& mutex, const DirectConfig& directCfg,
                        AuthFailures& authFailures);
void expireAuthFailures(std::mutex& mutex, AuthFailures& authFailures);
void registerSessionRoutes(http::Server& srv, bool isDirect, const bool& test,
                           const std::function<bool(const Req&)>& local,
                           const std::function<std::vector<Display>()>& available,
                           std::mutex& mutex, Tailnet& net, Rtc& rtc, Transfer& transfer,
                           SessionMap& sessions, DirectConfig& directCfg,
                           std::string& lastSessionError, uint64_t& lastSessionErrorAtMs,
                           std::optional<std::chrono::steady_clock::time_point>& idleSince);
void registerCommonRoutes(http::Server& srv, bool isDirect, const bool& test,
                          const bool& physicalModes, const std::wstring& web,
                          const std::function<bool(const Req&)>& local,
                          const std::function<std::vector<Display>()>& available,
                          std::mutex& mutex, Tailnet& net, Rtc& rtc, Transfer& transfer,
                          updater::RemoteManager& updaterMgr,
                          SessionMap& sessions, DirectConfig& directCfg,
                          std::string& directError, std::string& lastSessionError,
                          uint64_t& lastSessionErrorAtMs, bool& restorePending,
                          std::optional<std::chrono::steady_clock::time_point>& idleSince);
} // namespace tv::host_detail
