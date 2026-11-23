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
