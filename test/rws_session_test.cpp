#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include <Poco/Net/HTTPClientSession.h>
#include <Poco/Net/HTTPRequestHandler.h>
#include <Poco/Net/HTTPRequestHandlerFactory.h>
#include <Poco/Net/HTTPServer.h>
#include <Poco/Net/HTTPServerParams.h>
#include <Poco/Net/HTTPServerRequest.h>
#include <Poco/Net/HTTPServerResponse.h>
#include <Poco/Net/NameValueCollection.h>
#include <Poco/Net/ServerSocket.h>
#include <Poco/Timespan.h>

#include <abb_librws/rws_error.h>
#include <abb_librws/rws_poco_client.h>

using namespace Poco::Net;

// ---------------------------------------------------------------------------
// An OmniCore accepts 70 RWS sessions and refuses every sign-in after that
// ("Too many sessions 70/70") until old ones expire. These tests count the
// sessions a client leaves behind on a controller stand-in.
// ---------------------------------------------------------------------------

namespace
{
/**
 * \brief The controller's session rules: Basic auth without a session cookie opens a session,
 *        a request with a live cookie reuses it, and only /logout with that cookie closes it.
 */
struct FakeController
{
  std::mutex mutex;
  std::set<std::string> sessions;
  int opened{ 0 };
  int requests{ 0 };
  std::atomic<int> slow_responses{ 0 };  ///< Answer this many requests too late for the client.

  std::atomic<int> lost_requests{ 0 };   ///< Never act on or answer this many requests.
  std::atomic<int> failed_logouts{ 0 };  ///< Answer 503 to this many logouts, without acting on them.
  std::atomic<int> refused_sign_ins{ 0 };  ///< Open a session but still answer 401, as while booting.
  bool refuse_unknown_session{ false };  ///< Refuse a dead session cookie even with credentials.

  void handle(HTTPServerRequest& request, HTTPServerResponse& response)
  {
    if (lost_requests > 0)
    {
      --lost_requests;
      std::this_thread::sleep_for(std::chrono::milliseconds{ 300 });
      return;
    }
    if (slow_responses > 0)
    {
      --slow_responses;
      std::this_thread::sleep_for(std::chrono::milliseconds{ 300 });
    }

    std::lock_guard<std::mutex> lock{ mutex };
    ++requests;

    NameValueCollection cookies;
    request.getCookies(cookies);
    std::string session = cookies.get("-http-session-", "");
    bool const is_live = sessions.count(session) > 0;
    bool const is_logout = request.getURI() == "/logout";

    if (is_logout && failed_logouts > 0)
    {
      --failed_logouts;
      return reply(response, HTTPResponse::HTTP_SERVICE_UNAVAILABLE);
    }

    if (is_logout && is_live)
    {
      sessions.erase(session);
      response.add("Set-Cookie", "-http-session-=; path=/; expires=Tue, 07 Apr 2026 23:16:56 GMT");
      return reply(response, HTTPResponse::HTTP_NO_CONTENT);
    }

    if (!is_live)
    {
      if (!request.hasCredentials() || (refuse_unknown_session && !session.empty()))
      {
        response.set("WWW-Authenticate", "Basic realm=\"validusers@robapi.abb\"");
        return reply(response, HTTPResponse::HTTP_UNAUTHORIZED);
      }
      session = std::to_string(++opened);
      sessions.insert(session);
      response.add("Set-Cookie", "-http-session-=" + session + "; path=/; secure; httponly; SameSite=None");
      if (refused_sign_ins > 0)
      {
        --refused_sign_ins;
        return reply(response, HTTPResponse::HTTP_UNAUTHORIZED);
      }
    }

    // As logged by a real controller: "/logout, 401 Unauthorized, User is not loggedin".
    reply(response, is_logout ? HTTPResponse::HTTP_UNAUTHORIZED : HTTPResponse::HTTP_OK);
  }

  static void reply(HTTPServerResponse& response, HTTPResponse::HTTPStatus status)
  {
    response.setStatusAndReason(status);
    response.setContentLength(0);
    response.send();
  }

  size_t openSessions()
  {
    std::lock_guard<std::mutex> lock{ mutex };
    return sessions.size();
  }

  void expireSessions()
  {
    std::lock_guard<std::mutex> lock{ mutex };
    sessions.clear();
  }
};

struct Handler : HTTPRequestHandler
{
  explicit Handler(FakeController& controller) : controller{ controller } {}
  void handleRequest(HTTPServerRequest& request, HTTPServerResponse& response) override
  {
    controller.handle(request, response);
  }
  FakeController& controller;
};

struct HandlerFactory : HTTPRequestHandlerFactory
{
  explicit HandlerFactory(FakeController& controller) : controller{ controller } {}
  HTTPRequestHandler* createRequestHandler(const HTTPServerRequest&) override { return new Handler{ controller }; }
  FakeController& controller;
};
}  // namespace

class RWSSessionTest : public ::testing::Test
{
protected:
  RWSSessionTest()
    : socket{ 0 }
    , server{ new HandlerFactory{ controller }, socket, new HTTPServerParams }
    , http_session{ "127.0.0.1", socket.address().port() }
    , client{ http_session, "Default User", "robotics" }
  {
    Poco::Timespan const timeout{ 0, 100000 };
    http_session.setTimeout(timeout, timeout, timeout);
    server.start();
  }

  ~RWSSessionTest() { server.stopAll(true); }

  void waitForSlowResponse() { std::this_thread::sleep_for(std::chrono::milliseconds{ 400 }); }

  FakeController controller;
  ServerSocket socket;
  HTTPServer server;
  HTTPClientSession http_session;
  abb::rws::POCOClient client;
};

TEST_F(RWSSessionTest, logoutClosesTheSession)
{
  EXPECT_EQ(client.httpGet("/rw/system").httpStatus(), HTTPResponse::HTTP_OK);
  EXPECT_EQ(controller.openSessions(), 1u);

  client.logout("/logout");
  EXPECT_EQ(controller.openSessions(), 0u);
}

TEST_F(RWSSessionTest, logoutWithoutASessionSendsNothing)
{
  // rws_state_publisher, rws_service_provider and robot_control each hold a client that never
  // makes a request. Signing in just to sign out left a session behind for every one of them.
  client.logout("/logout");
  EXPECT_EQ(controller.requests, 0);
  EXPECT_EQ(controller.openSessions(), 0u);
}

TEST_F(RWSSessionTest, logoutOfAnExpiredSessionDoesNotSignInAgain)
{
  client.httpGet("/rw/system");
  controller.expireSessions();

  client.logout("/logout");
  EXPECT_EQ(controller.openSessions(), 0u);
}

TEST_F(RWSSessionTest, logoutIsRetriedOnce)
{
  client.httpGet("/rw/system");
  controller.lost_requests = 1;

  client.logout("/logout");
  EXPECT_EQ(controller.openSessions(), 0u);
}

TEST_F(RWSSessionTest, logoutIsRetriedOnceAfterAServerError)
{
  client.httpGet("/rw/system");
  controller.failed_logouts = 1;

  client.logout("/logout");
  EXPECT_EQ(controller.openSessions(), 0u);
}

TEST_F(RWSSessionTest, aFailedLogoutCanBeRepeated)
{
  client.httpGet("/rw/system");
  controller.failed_logouts = 2;

  EXPECT_THROW(client.logout("/logout"), abb::rws::ProtocolError);
  EXPECT_EQ(controller.openSessions(), 1u);

  client.logout("/logout");
  EXPECT_EQ(controller.openSessions(), 0u);
}

TEST_F(RWSSessionTest, aNewSessionIsNotForgottenWhileTheControllerBoots)
{
  client.httpGet("/rw/system");
  controller.slow_responses = 1;
  EXPECT_THROW(client.httpGet("/rw/system"), abb::rws::CommunicationError);
  waitForSlowResponse();
  controller.expireSessions();
  controller.refused_sign_ins = 1;

  client.httpGet("/rw/system");
  EXPECT_EQ(client.httpGet("/rw/system").httpStatus(), HTTPResponse::HTTP_OK);
  EXPECT_EQ(controller.openSessions(), 1u);
}

TEST_F(RWSSessionTest, aTimeoutKeepsTheSession)
{
  client.httpGet("/rw/system");

  for (int i = 0; i < 3; ++i)
  {
    controller.slow_responses = 1;
    EXPECT_THROW(client.httpGet("/rw/system"), abb::rws::CommunicationError);
    waitForSlowResponse();
    EXPECT_EQ(client.httpGet("/rw/system").httpStatus(), HTTPResponse::HTTP_OK);
  }
  EXPECT_EQ(controller.opened, 1);

  client.logout("/logout");
  EXPECT_EQ(controller.openSessions(), 0u);
}

class RWSRestartTest : public RWSSessionTest, public ::testing::WithParamInterface<bool>
{
};

INSTANTIATE_TEST_SUITE_P(RefuseUnknownSession, RWSRestartTest, ::testing::Bool());

TEST_P(RWSRestartTest, signsInAgainAfterTheControllerRestarts)
{
  controller.refuse_unknown_session = GetParam();
  client.httpGet("/rw/system");
  controller.slow_responses = 1;
  EXPECT_THROW(client.httpGet("/rw/system"), abb::rws::CommunicationError);
  waitForSlowResponse();
  controller.expireSessions();

  EXPECT_EQ(client.httpGet("/rw/system").httpStatus(), HTTPResponse::HTTP_OK);
  EXPECT_EQ(controller.openSessions(), 1u);
}
