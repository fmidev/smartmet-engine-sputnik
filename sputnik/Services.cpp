#include "Services.h"
#include "DoubleRandomForwarder.h"
#include "ExponentialConnectionsForwarder.h"
#include "InverseConnectionsForwarder.h"
#include "InverseLoadForwarder.h"
#include "LeastConnectionsForwarder.h"
#include "RandomForwarder.h"
#include "StickyForwarder.h"
#include <macgyver/DateTime.h>
#include <macgyver/Exception.h>
#include <macgyver/StringConversion.h>
#include <spine/HTTP.h>
#include <spine/Table.h>
#include <cstddef>
#include <iostream>
#include <map>
#include <string>

namespace SmartMet::Spine
{
class Reactor;
}  // namespace SmartMet::Spine

using namespace std::string_literals;

namespace SmartMet
{
BackendServicePtr Services::getService(const Spine::HTTP::Request& theRequest)
{
  try
  {
    const auto uri = theRequest.getResource();

    SmartMet::Spine::ReadLock lock(itsMutex);

    // Check that URI map for server list
    const std::string uri_prefix = itsPrefixMap(uri);
    auto pos = itsServicesByURI.find(uri_prefix);
    if (pos == itsServicesByURI.end())
    {
      // Nothing for this URI found on the list. Return with error.
      std::cout << Fmi::SecondClock::local_time() << " Nothing known about URI requested by "
                << theRequest.getClientIP() << " : " << uri_prefix << '\n';

      return {};
    }

    // Verify that the list of Services is not empty
    // (could happen if all backends fail to respond.)

    auto theBackendList = pos->second.first;
    if (theBackendList->empty())
    {
      // Nothing for this URI found. Return with error.
      std::cout << Fmi::SecondClock::local_time() << " Backend server list empty for URI " << uri
                << '\n';

      return {};
    }

    // Select the BackendServer for forwarding
    //
    // NOTE: Uses backend load information
    auto backendRandPtr = pos->second.second;
    std::size_t rndServerSlot = backendRandPtr->getBackend(*itsReactor, theRequest);
    auto theService = theBackendList->at(rndServerSlot);

#ifdef MYDEBUG
    std::cout << "Broadcast forwarding to backend: " << theService->Backend()->Name() << '\n';
#endif

    return theService;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

bool Services::removeBackend(const std::string& theHostname, int thePort, const std::string& theURI)
{
  try
  {
    SmartMet::Spine::WriteLock lock(itsMutex);

    for (auto& theURIs : itsServicesByURI)
      for (auto it = (*theURIs.second.first).begin(); it != (*theURIs.second.first).end();)
      {
        if (((*it)->Backend()->Name() == theHostname && (*it)->Backend()->Port() == thePort) &&
            (theURI.empty() || theURI == (*it)->URI()))
        {
          // The prefix entry was registered with the frontend URI of the service
          itsPrefixMap.removeBackend(theURIs.first, *it);
// Temporarily retire the server from the service.
#ifdef MYDEBUG
          std::cout << Fmi::SecondClock::local_time() << " Removing backend "
                    << (*it)->Backend()->Name() << " seq " << (*it)->SequenceNumber() << " URI "
                    << (*it)->URI() << '\n';
#endif
          theURIs.second.second->removeBackend(
              (*it)->Backend()->Name(), (*it)->Backend()->Port(), *itsReactor);
          it = (*theURIs.second.first).erase(it);
        }
        else
        {
#ifdef MYDEBUG
          std::cout << Fmi::SecondClock::local_time() << " Keeping backend "
                    << (*it)->Backend()->Name() << " seq " << (*it)->SequenceNumber() << " URI "
                    << (*it)->URI() << '\n';
#endif
          ++it;
        }
      }

    // If there are no services left, the requests fail until the backends
    // announce themselves again in the next broadcast replies. The process used
    // to kill itself here to force a restart, but backends are retired also
    // when they report high load, so an overload of the whole cluster killed
    // the frontend too, although rediscovery restores the services anyway.

    for (const auto& theURIs : itsServicesByURI)
    {
      if (!theURIs.second.first->empty())
        return true;
    }

    std::cout << Fmi::SecondClock::local_time()
              << " No services left, waiting for the backends to announce themselves again\n";

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

bool Services::queryBackendAlive(const std::string& theHostName, int thePort)
{
  try
  {
    SmartMet::Spine::ReadLock lock(itsSentinelMutex);

    std::string sname = theHostName + ":" + std::to_string(thePort);
    auto iter = itsSentinels.find(sname);
    if (iter != itsSentinels.end())
      return iter->second->getAlive();

    // Unknown backend, this should not happen
    return false;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Services::setBackendAlive(const std::string& theHostName, int thePort)
{
  try
  {
    SmartMet::Spine::ReadLock lock(itsSentinelMutex);

    std::string sname = theHostName + ":" + std::to_string(thePort);
    auto iter = itsSentinels.find(sname);
    if (iter != itsSentinels.end())
    {
#ifdef MYDEBUG
      std::cout << Fmi::SecondClock::local_time() << " Setting backend " << sname << " alive\n";
#endif
      iter->second->setAlive();
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Services::signalBackendConnection(const std::string& theHostName, int thePort)
{
  try
  {
    SmartMet::Spine::ReadLock lock(itsSentinelMutex);

    std::string sname = theHostName + ":" + std::to_string(thePort);
    auto iter = itsSentinels.find(sname);
    if (iter != itsSentinels.end())
    {
      iter->second->signalSentConnection();
#ifdef MYDEBUG
      unsigned int count = iter->second->getCurrentThrottle();
      std::cout << Fmi::SecondClock::local_time() << " Incremented backend " << sname
                << " connections to " << count << '\n';
#endif
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// Delete all service information from the list whose
// sequence number doesn't match the latest one.
//
// (This is used for timeouting unresponsive Broadcast requests.)
bool Services::latestSequence(int itsSequenceNumber)
{
  try
  {
    SmartMet::Spine::WriteLock lock(itsMutex);

#ifdef MYDEBUG
    std::cout << "UPDATING TO SEQ " << itsSequenceNumber << '\n';
#endif

    // Clean up services
    for (const auto& theURIs : itsServicesByURI)
      for (auto it = (*theURIs.second.first).begin(); it != (*theURIs.second.first).end();)
      {
        if ((*it)->SequenceNumber() != itsSequenceNumber)
        {
// Temporarily retire the server from the service.
#ifdef MYDEBUG
          std::cout << Fmi::SecondClock::local_time() << "Removing sequence "
                    << (*it)->SequenceNumber() << " backend " << (*it)->Backend()->Name() << " URI "
                    << (*it)->URI() << '\n';
#endif

          // Remove this entry as it has unmatching sequence number. The prefix entry was
          // registered with the frontend URI and the sequence number of the service.
          itsPrefixMap.removeBackend(theURIs.first, *it);
          theURIs.second.second->removeBackend(
              (*it)->Backend()->Name(), (*it)->Backend()->Port(), *itsReactor);
          it = (*theURIs.second.first).erase(it);
        }
        else
        {
#ifdef MYDEBUG
          std::cout << Fmi::SecondClock::local_time() << "  sequence " << (*it)->SequenceNumber()
                    << " backend " << (*it)->Backend()->Name() << " URI " << (*it)->URI() << '\n';
#endif
          ++it;
        }
      }

    // Clean up info requests - remove entries from backends that didn't respond
    for (auto& infoReqPair : itsBackendInfoRequests)
    {
      auto& requestList = infoReqPair.second;
      if (requestList)
      {
        for (auto it = requestList->begin(); it != requestList->end();)
        {
          if ((*it)->SequenceNumber() != itsSequenceNumber)
          {
#ifdef MYDEBUG
            std::cout << Fmi::SecondClock::local_time() << "Removing info request sequence "
                      << (*it)->SequenceNumber() << " backend " << (*it)->Backend()->Name()
                      << " name " << (*it)->Name() << '\n';
#endif
            it = requestList->erase(it);
          }
          else
          {
#ifdef MYDEBUG
            std::cout << Fmi::SecondClock::local_time() << "  info request sequence "
                      << (*it)->SequenceNumber() << " backend " << (*it)->Backend()->Name()
                      << " name " << (*it)->Name() << '\n';
#endif
            ++it;
          }
        }
      }
    }

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

bool Services::addService(const BackendServicePtr& theBackendService,
                          const std::string& theFrontendURI,
                          float theLoad,
                          unsigned int theThrottle)
{
  try
  {
    // Sanity check
    if (!theBackendService)
      return false;

    // Check if URI is already known

#ifdef MYDEBUG
    std::cout << Fmi::SecondClock::local_time() << " Adding service "
              << theBackendService->Backend()->Name() << " seq "
              << theBackendService->SequenceNumber() << " URI " << theFrontendURI << '\n';
#endif

    SmartMet::Spine::WriteLock lock(itsMutex);

    if (theBackendService->DefinesPrefix())
    {
      itsPrefixMap.addPrefix(theFrontendURI, theBackendService);
    }

    const auto pos = itsServicesByURI.find(theFrontendURI);
    if (pos != itsServicesByURI.end())
    {
      // URI already known, take the URI's existing std::list
      pos->second.first->push_back(theBackendService);
      pos->second.second->addBackend(theBackendService->Backend()->Name(),
                                     theBackendService->Backend()->Port(),
                                     theLoad,
                                     *itsReactor);
    }
    else
    {
      // URI not known, make new list
      BackendServiceListPtr newlist(new BackendServiceList());
      newlist->push_back(theBackendService);

      BackendForwarderPtr theForwarder;
      switch (itsFwdMode)
      {
        case ForwardingMode::InverseLoad:
          theForwarder = BackendForwarderPtr(new InverseLoadForwarder(itsBalancingCoefficient));
          break;
        case ForwardingMode::Random:
          theForwarder = BackendForwarderPtr(new RandomForwarder);
          break;
        case ForwardingMode::DoubleRandom:
          theForwarder = BackendForwarderPtr(new DoubleRandomForwarder);
          break;
        case ForwardingMode::LeastConnections:
          theForwarder = BackendForwarderPtr(new LeastConnectionsForwarder);
          break;
        case ForwardingMode::InverseConnections:
          theForwarder =
              BackendForwarderPtr(new InverseConnectionsForwarder(itsBalancingCoefficient));
          break;
        case ForwardingMode::ExponentialConnections:
          theForwarder =
              BackendForwarderPtr(new ExponentialConnectionsForwarder(itsBalancingCoefficient));
          break;
        case ForwardingMode::Sticky:
          theForwarder =
              BackendForwarderPtr(new StickyForwarder(itsBalancingCoefficient, itsCookieName));
          break;
      }

      theForwarder->addBackend(theBackendService->Backend()->Name(),
                               theBackendService->Backend()->Port(),
                               theLoad,
                               *itsReactor);

      itsServicesByURI[theFrontendURI] = std::make_pair(newlist, theForwarder);
    }

    // Update sentinel information for this backend
    SmartMet::Spine::WriteLock sentinelLock(itsSentinelMutex);

    std::string sname = theBackendService->Backend()->Name() + ":" +
                        std::to_string(theBackendService->Backend()->Port());

    auto it = itsSentinels.find(sname);
    if (it == itsSentinels.end())
    {
      itsSentinels.insert(std::make_pair(sname, std::make_shared<BackendSentinel>(theThrottle)));
    }
    else
    {
      // Make a new sentinel, updating the throttle value
      itsSentinels.erase(it);
      itsSentinels.insert(std::make_pair(sname, std::make_shared<BackendSentinel>(theThrottle)));
    }

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief List backends with given service or all services
 */
// ----------------------------------------------------------------------

std::unique_ptr<SmartMet::Spine::Table> Services::backends(const std::string& service,
                                                           bool full) const
{
  try
  {
    SmartMet::Spine::ReadLock lock(itsMutex);

    std::unique_ptr<SmartMet::Spine::Table> ret = std::make_unique<SmartMet::Spine::Table>();

    std::string serviceuri = "/" + itsPrefixMap(service);

    ret->setTitle("Backends"s + (service.empty() ? "" : " for service " + service));
    if (full)
      ret->setNames({"Backend", "IP", "Port"});
    else
      ret->setNames({"Backend"});

    // List all backends with matching URI
    std::set<std::string> listedIds;  // To avoid listing the same backend multiple times if it appears in multiple URIs

    std::size_t row = 0;
    for (const auto& uri : itsServicesByURI)
    {
      if (uri.first == serviceuri)
      {
        for (const auto& backend : *uri.second.first)
        {
          const std::string backendName = backend->Backend()->Name();
          const std::string backendIP = backend->Backend()->IP();
          const int backendPort = backend->Backend()->Port();
          const std::string id = backendName + "|" + backendIP + "|" + std::to_string(backendPort);
          if (!listedIds.insert(id).second)
            continue;  // This backend has already been listed, skip it

          ret->set(0, row, backendName);
          if (full)
          {
            ret->set(1, row, backendIP);
            ret->set(2, row, Fmi::to_string(backendPort));
          }
          ++row;
        }
      }
    }

    return ret;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Return list of backends with given service or all service
 */
// ----------------------------------------------------------------------

Services::BackendList Services::getBackendList(const std::string& service) const
{
  try
  {
    SmartMet::Spine::ReadLock lock(itsMutex);

    std::string serviceuri = "/" + itsPrefixMap(service);

    // List all backends with matching URI

    BackendList theList;
    for (const auto& uri : itsServicesByURI)
    {
      if (uri.first == serviceuri)
      {
        for (const auto& backend : *uri.second.first)
        {
          theList.push_back(boost::make_tuple(
              backend->Backend()->Name(), backend->Backend()->IP(), backend->Backend()->Port()));
        }
      }
    }

    return theList;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Return list of backends providing the given info request
 */
// ----------------------------------------------------------------------

Services::BackendList Services::getInfoRequestBackendList(const std::string& infoRequestName) const
{
  try
  {
    SmartMet::Spine::ReadLock lock(itsMutex);

    BackendList theList;

    // Find the info request by name
    auto pos = itsBackendInfoRequests.find(infoRequestName);
    if (pos != itsBackendInfoRequests.end() && pos->second)
    {
      // List all backends providing this info request
      for (const auto& infoRequest : *pos->second)
      {
        theList.push_back(boost::make_tuple(
            infoRequest->Backend()->Name(),
            infoRequest->Backend()->IP(),
            infoRequest->Backend()->Port()));
      }
    }

    return theList;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Generate status report
 */
// ----------------------------------------------------------------------

void Services::status(std::ostream& out, bool full) const
{
  try
  {
    SmartMet::Spine::ReadLock lock(itsMutex);

    // Read the Backend information list

    out << "<ul>\n";
    for (const auto& uri : itsServicesByURI)
    {
      out << "<li>URI " << uri.first << "</li>\n";

      out << "<ol>\n";
      for (const auto& backend : *uri.second.first)
      {
        out << "<li>" << backend->Backend()->Name() << backend->URI();
        if (full)
        {
          out << " [" << backend->Backend()->IP() << ":" << backend->Backend()->Port() << "]"
              << " [Sequence " << backend->SequenceNumber() << "]";
        }
        out << "</li>\n";
      }
      out << "</ol>\n";
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Add backend info request
 */
// ----------------------------------------------------------------------

bool Services::addBackendInfoRequest(const BackendInfoRequestPtr& theRequest)
{
  try
  {
    // Sanity check
    if (!theRequest)
      return false;

#ifdef MYDEBUG
    std::cout << Fmi::SecondClock::local_time() << " Adding info request "
              << theRequest->Backend()->Name() << " seq "
              << theRequest->SequenceNumber() << " name " << theRequest->Name() << '\n';
#endif

    SmartMet::Spine::WriteLock lock(itsMutex);

    const auto pos = itsBackendInfoRequests.find(theRequest->Name());
    if (pos != itsBackendInfoRequests.end())
    {
      // Info request name already known, add to the existing list
      pos->second->push_back(theRequest);
    }
    else
    {
      // Info request name not known, make new list
      BackendInfoRequestListPtr newlist(new BackendInfoRequestList());
      newlist->push_back(theRequest);
      itsBackendInfoRequests[theRequest->Name()] = newlist;
    }

    return true;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Get all unique info request names from all backends
 */
// ----------------------------------------------------------------------

std::set<std::string> Services::getInfoRequestNames() const
{
  try
  {
    SmartMet::Spine::ReadLock lock(itsMutex);

    std::set<std::string> names;
    for (const auto& item : itsBackendInfoRequests)
    {
      // Only include if there's at least one backend providing this info request
      if (item.second && !item.second->empty())
      {
        names.insert(item.first);
      }
    }

    return names;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Services::setForwarding(const std::string& theMode,
                             float balancingCoefficient,
                             const std::string& cookieName)
{
  try
  {
    if (theMode == "inverseload")
      itsFwdMode = ForwardingMode::InverseLoad;
    else if (theMode == "random")
      itsFwdMode = ForwardingMode::Random;
    else if (theMode == "doublerandom")
      itsFwdMode = ForwardingMode::DoubleRandom;
    else if (theMode == "inverseconnections")
      itsFwdMode = ForwardingMode::InverseConnections;
    else if (theMode == "leastconnections")
      itsFwdMode = ForwardingMode::LeastConnections;
    else if (theMode == "exponentialconnections")
      itsFwdMode = ForwardingMode::ExponentialConnections;
    else if (theMode == "sticky")
      itsFwdMode = ForwardingMode::Sticky;
    else
      throw Fmi::Exception(BCP, "Unknown backend forwarding mode: '" + theMode + "'");

    itsBalancingCoefficient = balancingCoefficient;
    itsCookieName = cookieName;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Services::setReactor(Spine::Reactor& theReactor)
{
  itsReactor = &theReactor;
}

}  // namespace SmartMet
