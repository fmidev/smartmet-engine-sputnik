#include "BackendInfoRequest.h"
#include "BackendServer.h"
#include "BackendService.h"
#include "BroadcastMessage.pb.h"
#include "Engine.h"
#include "Services.h"
#include <boost/thread.hpp>
#include <macgyver/Exception.h>
#include <spine/Reactor.h>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <utility>

namespace SmartMet
{
namespace Engine
{
namespace Sputnik
{
// Frontend
void Engine::sendDiscoveryRequest(std::string& theMessageBuffer, int theSequenceNumber)
{
  if (Spine::Reactor::isShuttingDown())
    return;

  try
  {
    // Create a Service message
    SmartMet::BroadcastMessage theMessage;

    // Message header
    theMessage.set_name(itsHostname);
    theMessage.set_messagetype(SmartMet::BroadcastMessage::SERVICE_DISCOVERY_REQUEST);
    theMessage.set_seqnum(theSequenceNumber);

    // Serialize BroadcastMessage
    theMessage.SerializeToString(&theMessageBuffer);

#ifdef MYDEBUG
    std::cout << "Sending request " << theSequenceNumber << '\n';
#endif
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// Backend
void Engine::sendDiscoveryReply(std::string& theMessageBuffer, int theSequenceNumber)
{
  if (Spine::Reactor::isShuttingDown())
    return;

  try
  {
    static unsigned corenum = boost::thread::hardware_concurrency();

    // Create a Service message
    SmartMet::BroadcastMessage message;

    // Message header
    message.set_name(itsHostname);
    message.set_messagetype(SmartMet::BroadcastMessage::SERVICE_DISCOVERY_REPLY);
    message.set_seqnum(theSequenceNumber);

    // The Server
    auto* host = message.mutable_host();

    if (host == nullptr)
    {
      std::cerr << "Broadcast failed to acquire host information\n";
      return;
    }

    // Get the system load average
    double currentLoad = 0;
    getloadavg(&currentLoad, 1);

    // Report the per-core load average
    currentLoad /= corenum;

    host->set_ip(itsHttpAddress);
    host->set_port(boost::numeric_cast<int32_t>(itsHttpPort));
    host->set_comment(itsComment);
    host->set_load(boost::numeric_cast<float>(currentLoad));
    host->set_throttle(boost::numeric_cast<int32_t>(itsThrottleLimit));

    // The Services
    SmartMet::BroadcastMessage::Service* theService = nullptr;

    // Better not call the reactor if shutdown is in progress
    if (Spine::Reactor::isShuttingDown())
      return;

    auto theHandlers = itsReactor->getURIMap();

    for (const auto& handler : theHandlers)
    {
      theService = message.add_services();
      if (theService == nullptr)
      {
        std::cerr << "Broadcast found a null service\n";
      }
      else
      {
        theService->set_uri(handler.first);
        // Unused fields, required by the message format
        theService->set_lastupdate(0);
        theService->set_allowcache(false);
        theService->set_is_prefix(itsReactor->isURIPrefix(handler.first));
      }
    }

    // Add info queries (admin request names)
    if (Spine::Reactor::isShuttingDown())
      return;

    auto infoRequestNames = itsReactor->getAdminRequestNames();
    for (const auto& name : infoRequestNames)
    {
      auto* infoQuery = message.add_infoquery();
      if (infoQuery == nullptr)
      {
        std::cerr << "Broadcast found a null info query\n";
      }
      else
      {
        infoQuery->set_name(name);
        infoQuery->set_lastupdate(0);  // Unused, required by the message format
      }
    }

    message.SerializeToString(&theMessageBuffer);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// Backend
void Engine::processRequest(const SmartMet::BroadcastMessage& theMessage,
                            std::string& theResponseBuffer)
{
  if (Spine::Reactor::isShuttingDown())
    return;

  try
  {
    // A message without its required fields was not parsed from a valid datagram. Its
    // default type is a request, which must not be answered.
    if (!theMessage.IsInitialized())
      return;

    switch (theMessage.messagetype())
    {
      case BroadcastMessage::SERVICE_DISCOVERY_REQUEST:
        sendDiscoveryReply(theResponseBuffer, theMessage.seqnum());
        break;
      case BroadcastMessage::SERVICE_DISCOVERY_REPLY:
      case BroadcastMessage::SERVICE_DISCOVERY_BEACON:
        break;
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// Frontend
void Engine::processReply(const SmartMet::BroadcastMessage& theMessage)
{
  if (Spine::Reactor::isShuttingDown())
    return;

  try
  {
    // Check that message type is correct
    if (theMessage.messagetype() != SmartMet::BroadcastMessage::SERVICE_DISCOVERY_REPLY)
    {
      // Packet was not a correct one for this Frontend
      return;
    }

    // Check that the required messages are present
    if (!theMessage.has_host() || theMessage.services_size() == 0)
    {
      // Packet didn't contain the required SERVICE_DISCOVERY_REPLY fields
      return;
    }

    const auto& host = theMessage.host();

    // The message is an unauthenticated datagram: a negative throttle limit must not
    // throw from the conversions below, which would terminate the IO thread
    if (host.throttle() < 0)
      return;

    // Create a new backend
    BackendServerPtr theServer(
        new BackendServer(theMessage.name(),
                          host.ip(),
                          host.port(),
                          host.comment(),
                          host.load(),
                          boost::numeric_cast<unsigned int>(host.throttle())));
#ifdef MYDEBUG
    std::cout << "Processing reply " << theMessage.seqnum() << " from " << theMessage.name()
              << '\n';
#endif

    for (int i = 0; i < theMessage.services_size(); i++)
    {
      const auto& service = theMessage.services(i);
      const bool is_prefix = service.has_is_prefix() && service.is_prefix();
      BackendServicePtr theService = std::make_shared<BackendService>(theServer,
                                                                      service.uri(),
                                                                      service.lastupdate(),
                                                                      service.allowcache(),
                                                                      theMessage.seqnum(),
                                                                      is_prefix);

      // Add this BackendService to the list of Services
      itsServices.addService(theService,
                             service.uri(),
                             host.load(),
                             boost::numeric_cast<unsigned int>(host.throttle()));

      // Generate a unique URI to allow using only this particular host.
      std::string itsDirectURI;
      itsDirectURI = "/";
      itsDirectURI += theMessage.name();
      itsDirectURI += service.uri();

      // Add per-host service URI
      itsServices.addService(theService,
                             itsDirectURI,
                             host.load(),
                             boost::numeric_cast<unsigned int>(host.throttle()));
    }

    // Process info queries
    for (int i = 0; i < theMessage.infoquery_size(); i++)
    {
      const auto& infoQuery = theMessage.infoquery(i);
      BackendInfoRequestPtr theInfoRequest = std::make_shared<BackendInfoRequest>(
          theServer,
          infoQuery.name(),
          infoQuery.lastupdate(),
          theMessage.seqnum());

      // Add this BackendInfoRequest to the list of info requests
      itsServices.addBackendInfoRequest(theInfoRequest);
    }

    // We have received a valid response, increment the counter
    ++itsReceivedResponses;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

}  // namespace Sputnik
}  // namespace Engine
}  // namespace SmartMet
