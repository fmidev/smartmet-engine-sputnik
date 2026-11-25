#define BOOST_TEST_MODULE "SputnikEngineTest"

#include "BroadcastMessage.pb.h"
#include "Engine.h"
#include <boost/test/included/unit_test.hpp>
#include <spine/Options.h>
#include <spine/Reactor.h>
#include <memory>

using namespace SmartMet;

namespace
{
std::unique_ptr<Spine::Reactor> make_reactor()
{
  Spine::Options opts;
  opts.configfile = "cnf/reactor.conf";
  opts.parseConfig();
  return std::make_unique<Spine::Reactor>(opts);
}

Spine::Reactor& reactor()
{
  static auto instance = make_reactor();
  return *instance;
}
}  // namespace

// A reply is an unauthenticated UDP datagram. One with a negative throttle value must be
// ignored: the exception from converting it to an unsigned value used to propagate out of
// the IO thread and terminate the server.

BOOST_AUTO_TEST_CASE(reply_with_negative_throttle_is_ignored)
{
  reactor();
  Engine::Sputnik::Engine engine("cnf/sputnik.conf");

  BroadcastMessage message;
  message.set_messagetype(BroadcastMessage::SERVICE_DISCOVERY_REPLY);
  message.set_name("backend");
  message.set_seqnum(1);

  auto* host = message.mutable_host();
  host->set_ip("127.0.0.1");
  host->set_port(8080);
  host->set_comment("test");
  host->set_load(1.0F);
  host->set_throttle(-1);

  auto* service = message.add_services();
  service->set_uri("/x");
  service->set_lastupdate(0);
  service->set_allowcache(true);

  BOOST_CHECK_NO_THROW(engine.processReply(message));
  BOOST_CHECK(engine.getServices().itsServicesByURI.empty());
}

// A request is an unauthenticated UDP datagram too. One which cannot be parsed, an empty one
// for example, leaves the message without its required fields, and the default message type
// is a discovery request: it must not be answered with the list of services.

BOOST_AUTO_TEST_CASE(invalid_request_is_not_answered)
{
  Engine::Sputnik::Engine engine("cnf/sputnik.conf");
  engine.launch(Engine::Sputnik::Unknown, &reactor());

  std::string response;

  BroadcastMessage empty;
  BOOST_CHECK(!empty.ParseFromString(""));
  engine.processRequest(empty, response);
  BOOST_CHECK(response.empty());

  BroadcastMessage request;
  request.set_messagetype(BroadcastMessage::SERVICE_DISCOVERY_REQUEST);
  request.set_name("frontend");
  request.set_seqnum(7);
  engine.processRequest(request, response);

  BroadcastMessage reply;
  BOOST_CHECK(reply.ParseFromString(response));
  BOOST_CHECK_EQUAL(reply.seqnum(), 7);
}
