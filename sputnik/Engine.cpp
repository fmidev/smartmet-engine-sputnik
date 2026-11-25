#include "Engine.h"
#include "BroadcastMessage.pb.h"
#include "Services.h"
#include <boost/thread.hpp>
#include <macgyver/DateTime.h>
#include <macgyver/Exception.h>
#include <macgyver/StringConversion.h>
#include <macgyver/ThreadName.h>
#include <spine/ConfigBase.h>
#include <spine/Convenience.h>
#include <spine/Options.h>
#include <spine/Reactor.h>
#include <ctime>
#include <iostream>
#include <memory>
#include <sstream>
#include <utility>

namespace SmartMet
{
namespace Engine
{
namespace Sputnik
{
namespace  // anonymous
{
// ----------------------------------------------------------------------
/*!
 * \brief Format a pause deadline for an operator to read
 *
 * The zone is spelled out since the deadline is UTC while the server log
 * timestamps beside it are local.
 */
// ----------------------------------------------------------------------

std::string format_deadline(const Fmi::DateTime& theTime)
{
  return Fmi::to_simple_string(theTime) + " UTC";
}
}  // namespace

Engine::Engine(const char* theConfig)
    : itsMode(Unknown),
      itsSocket(itsIoService, boost::asio::ip::udp::v4()),
      itsReceiveBuffer(),
      itsResponseDeadlineTimer(itsIoService)
{
  try
  {
    // Read and parse configuration

    SmartMet::Spine::ConfigBase conf(theConfig);

    const SmartMet::Spine::Reactor* reactor = SmartMet::Spine::Reactor::instance;
    if (reactor == nullptr)
      throw Fmi::Exception(BCP, "Reactor instance is not available during Engine construction");
    itsHttpPort = reactor->getOptions().port;

    // Frontend parameters

    conf.get_config_array("backendUdpListeners", itsBackendUdpListeners);

    itsFrontendUdpAddress = conf.get_optional_config_param<std::string>("frontendUdpAddress", "0.0.0.0");
    itsFrontendUdpPort = conf.get_optional_config_param<int>("frontendUdpPort", 0);

    itsForwardingMode = conf.get_optional_config_param<std::string>("forwarding", "random");
    itsBalanceFactor = conf.get_optional_config_param<float>("balance_factor", 2.0F);
    itsStickyCookie =
        conf.get_optional_config_param<std::string>("sticky_cookie", "smartmet-session-id");

    itsHeartBeatInterval = conf.get_optional_config_param<int>("heartbeat.interval", 5);
    itsHeartBeatTimeout = conf.get_optional_config_param<int>("heartbeat.timeout", 2);
    itsMaxSkippedCycles = conf.get_optional_config_param<int>("heartbeat.max_skipped_cycles", 2);

    // Backend parameters

    if (conf.get_optional_config_param<bool>("pause", false))
    {
      itsPauseDeadLine = PAUSED_FOREVER;
      std::cout << Spine::log_time_str() << " *** Sputnik paused during startup\n";
    }

    itsHostname = conf.get_optional_config_param<std::string>("hostname", "localhost");
    itsHttpAddress = conf.get_optional_config_param<std::string>("httpAddress", "127.0.0.1");
    //itsHttpPort = conf.get_optional_config_param<int>("httpPort", 80);
    itsUdpListenerAddress =
        conf.get_optional_config_param<std::string>("udpListenerAddress", "127.0.0.1");
    itsUdpListenerPort = conf.get_optional_config_param<int>("udpListenerPort", COMM_UDP_PORT);
    itsComment = conf.get_optional_config_param<std::string>(
        "comment", "No comments associated with this server");

    itsThrottleLimit = conf.get_optional_config_param<int>("throttle", 0);

    // Setup the correct values for broadcast

    itsBackendSocket.address(boost::asio::ip::make_address_v4(itsUdpListenerAddress));
    itsBackendSocket.port(itsUdpListenerPort);

    // Reuse address for easier restart
    boost::asio::ip::udp::socket::reuse_address reuse(true);
    itsSocket.set_option(reuse);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Constructor failed!");
  }
}

// No-op, since construction is trivial
void Engine::init() {}
// ----------------------------------------------------------------------
/*!
 * \brief Shutdown the engine
 */
// ----------------------------------------------------------------------

void Engine::shutdown()
{
  try
  {
    std::cout << "  -- Shutdown requested (sputnik)\n";
    stopIoService();
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Shutdown failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Stop the IO service and wait for the thread that runs it
 *
 * The join is what matters here. A boost::thread detaches when it is destroyed
 * rather than terminating, so without it itsIoService could be destroyed while
 * the sputnik-io thread was still on its way out of run(). A thread leaving
 * run() puts asio's task_operation_ sentinel back into the scheduler's queue,
 * and while scheduler::shutdown() knows to skip that sentinel when it drains
 * the queue, ~op_queue() does not: it calls the sentinel's func_, which is a
 * null pointer by construction. The result was a SIGSEGV at process exit, rare
 * enough to look random and reproducible only by luck.
 *
 * Stopping the service does not interrupt a handler that is already running,
 * and the heartbeat handler sleeps for heartbeat.interval seconds at a time
 * (it checks Reactor::isShuttingDown() when it wakes), so on a frontend this
 * may wait out one heartbeat interval. That is the price of shutting down in
 * the right order.
 */
// ----------------------------------------------------------------------

void Engine::stopIoService()
{
  itsIoService.stop();

  if (!itsAsyncThread)
    return;

  // Joining the IO thread from a handler running on it would deadlock
  if (itsAsyncThread->get_id() == boost::this_thread::get_id())
    return;

  if (itsAsyncThread->joinable())
    itsAsyncThread->join();

  itsAsyncThread.reset();
}

Engine::~Engine()
{
  // shutdown() is not guaranteed to have been called - and the IO thread must
  // not outlive the io_context it runs, whichever way we got here
  try
  {
    stopIoService();
  }
  catch (...)
  {
    std::cout << Fmi::Exception::Trace(BCP, "Failed to stop the sputnik IO service") << std::endl;
  }

  // Debug message
  std::cout << "\t + Broadcast Service Discovery Engine shutting down\n";
}

// Start actively listen to UDP broadcasts on the network
void Engine::backendMode()
{
  try
  {
    try
    {
      itsSocket.bind(itsBackendSocket);
    }
    catch (const boost::system::system_error& err)
    {
      throw Fmi::Exception(
          BCP, "Error: Broadcast Backend can't bind datagram socket: " + std::string(err.what()));
    }

    // Start the async loop for incoming UDP/IP requests
    startListening();
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Engine::frontendMode()
{
  try
  {
    std::cout << "Using Broadcast balancing configuration: balance factor => " << itsBalanceFactor
              << ", mode => " << itsForwardingMode;
    if (itsForwardingMode == "sticky")
      std::cout << ", sticky cookie => " << itsStickyCookie;
    std::cout << '\n';

    itsServices.setForwarding(itsForwardingMode, itsBalanceFactor, itsStickyCookie);

    boost::system::error_code e;

    // Set is as broadcast
    itsSocket.set_option(boost::asio::socket_base::broadcast(true), e);
    if (e.value() != boost::system::errc::success)
    {
      // Log error and exit
      throw Fmi::Exception(
          BCP,
          "Error: Broadcast Frontend was unable to set UDP/IP broadcast option: " + e.message());
    }

    // Bind the socket to configured frontend address and port
    boost::asio::ip::udp::endpoint frontend_endpoint(
        boost::asio::ip::make_address_v4(itsFrontendUdpAddress),
        itsFrontendUdpPort);
    itsSocket.bind(frontend_endpoint, e);
    if (e.value() != boost::system::errc::success)
    {
      // Log error and exit
      throw Fmi::Exception(BCP, "Error: Frontend can't bind local address: " + e.message());
    }

    std::cout << "Frontend bound to UDP address: " << itsFrontendUdpAddress << ":" 
              << (itsFrontendUdpPort == 0 ? itsSocket.local_endpoint().port() : itsFrontendUdpPort) << '\n';

    startServiceDiscovery();
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Engine::handleDeadlineTimer(const boost::system::error_code& err)
{
  try
  {
    if (err == boost::asio::error::operation_aborted)
    {
      // The timer was manually cancelled, should not happen;
      return;
    }

    // Cancel all and any pending async operations
    itsSocket.cancel();

    // Clean the service list of old entries only if we have received at least one response
    if (itsReceivedResponses > 0)
    {
      itsServices.latestSequence(boost::numeric_cast<int>(itsFrontendSequence));
      // Reset the skipped cycle counter, skipped cycles must be sequential
      itsSkippedCycles = 0;
    }
    else
    {
      // No responses received, see if we have exceeded maximum skipped cycles

      ++itsSkippedCycles;

      if (itsSkippedCycles > itsMaxSkippedCycles)
      {
        // Maximum skipped cycles exceeded, clean the service map
        itsServices.latestSequence(boost::numeric_cast<int>(itsFrontendSequence));

        // Reset the skipped cycle counter
        itsSkippedCycles = 0;
      }
    }

    // Reset the response counter
    itsReceivedResponses = 0;

    // Sleep until the next heart beat
    boost::this_thread::sleep_for(boost::chrono::seconds(itsHeartBeatInterval));

    if (Spine::Reactor::isShuttingDown())
      return;

    startServiceDiscovery();
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Engine::handleFrontendRead(const boost::system::error_code& e, std::size_t bytes_transferred)
{
  try
  {
    if (e == boost::asio::error::operation_aborted)
    {
      // The operation was aborted by the deadline timer;
      return;
    }

    if (!e)
    {
#ifdef MYDEBUG
      std::cout << "Broadcast received data from " << itsRemoteEnd.address().to_string() << ":"
                << itsRemoteEnd.port() << '\n';
#endif

      // Construct a std::string from the buffer contents
      std::string receiveBuffer(itsReceiveBuffer.begin(), bytes_transferred);
      SmartMet::BroadcastMessage message;

      // Call the Reply processing function, unless the datagram is not a whole message
      if (message.ParseFromString(receiveBuffer))
        processReply(message);
    }

    // Start a new receive event
    itsSocket.async_receive_from(
        boost::asio::buffer(itsReceiveBuffer),
        itsRemoteEnd,
        [this](const boost::system::error_code& err, std::size_t bytes_transferred)
        { this->handleFrontendRead(err, bytes_transferred); });
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Engine::startServiceDiscovery()
{
  try
  {
    itsFrontendSequence = (itsFrontendSequence + 1) % 65535;

    std::string theRequestBuffer;
    sendDiscoveryRequest(theRequestBuffer, boost::numeric_cast<int>(itsFrontendSequence));

    // Send the discovery requests
    try
    {
      for (const auto& st : itsBackendUdpListeners)
      {
        auto idx = st.find(':');
        if (idx != std::string::npos)
        {
          std::string addr = st.substr(0, idx);
          std::string port = st.substr(idx + 1);

          // std::cout << addr << ":" << port << "\n";

          boost::asio::ip::udp::endpoint dest;
          dest.address(boost::asio::ip::make_address_v4(addr));
          dest.port(Fmi::stoi(port));
          itsSocket.send_to(boost::asio::buffer(theRequestBuffer), dest);
        }
      }
    }
    catch (const boost::system::system_error& err)
    {
      std::cerr << "Error: Broadcast failed to send discovery request: " << err.what() << '\n';
    }

    itsSocket.async_receive_from(
        boost::asio::buffer(itsReceiveBuffer),
        itsRemoteEnd,
        [this](const boost::system::error_code& err, std::size_t bytes_transferred)
        { this->handleFrontendRead(err, bytes_transferred); });

    // Reset the response deadline timer
    itsResponseDeadlineTimer.expires_after(std::chrono::seconds(itsHeartBeatTimeout));
    itsResponseDeadlineTimer.async_wait([this](const boost::system::error_code& err)
                                        { this->handleDeadlineTimer(err); });
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Engine::startListening()
{
  try
  {
    itsSocket.async_receive_from(
        boost::asio::buffer(itsReceiveBuffer),
        itsRemoteEnd,
        [this](const boost::system::error_code& err, std::size_t bytes_transferred)
        { this->handleBackendRead(err, bytes_transferred); });
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Engine::handleBackendRead(const boost::system::error_code& e, std::size_t bytes_transferred)
{
  try
  {
    if (Spine::Reactor::isShuttingDown())
      return;

    if (e)
    {
      // Some error occurred in receive
      std::cerr << "Broadcast UDP receive encountered an error: " << e.message() << '\n';
    }
    else if (isPaused())
    {
      // std::cout << Spine::log_time_str() << " Sputnik paused, not responding\n";
    }
    else if (itsReactor->isLoadHigh())
    {
      std::cout << Spine::log_time_str() << " Sputnik will not respond to frontend, high load\n";
    }
    else
    {
      // No error, proceed
#ifdef MYDEBUG
      std::cout << "Broadcast received data from " << itsRemoteEnd.address().to_string() << ":"
                << itsRemoteEnd.port() << '\n';
#endif

      // Construct a std::string from the buffer contents
      std::string receiveBuffer(itsReceiveBuffer.begin(), bytes_transferred);
      std::string responseBuffer;
      SmartMet::BroadcastMessage message;
      const bool valid = message.ParseFromString(receiveBuffer);

      if (Spine::Reactor::isShuttingDown())
        return;

      // Call the Reply processing function, unless the datagram is not a whole message
      if (valid)
        processRequest(message, responseBuffer);

      // Send response back to sender if responseBuffer is not empty
      if (!responseBuffer.empty())
      {
        // Send response back to sender
        try
        {
          itsSocket.send_to(boost::asio::buffer(responseBuffer), itsRemoteEnd);
        }
        catch (const boost::system::system_error& err)
        {
          std::cerr << "Error: Broadcast failed to send response: " << err.what() << '\n';
        }
      }
    }

    // Go back to listen the socket
    startListening();
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Engine::launch(BroadcastMode theMode, SmartMet::Spine::Reactor* theReactor)
{
  using namespace boost::placeholders;

  try
  {
    // Save reactor instance permanently for callbacks
    itsReactor = theReactor;

    itsServices.setReactor(*theReactor);

    // Save working mode and callback function permanently
    itsMode = theMode;

    // Launch the appropriate method

    switch (itsMode)
    {
      case Backend:
        backendMode();
        break;
      case Frontend:
        frontendMode();
        // Add hook for response based backend heartbeat
        if (!theReactor->addBackendConnectionFinishedHook(
                "sputnik_backend_hearbeat_hook",
                [this](const std::string& theHostName,
                       int thePort,
                       SmartMet::Spine::HTTP::ContentStreamer::StreamerStatus theStatus)
                { setBackendAlive(theHostName, thePort, theStatus); }))
        {
          throw Fmi::Exception(BCP, "Broadcast failed to add backend heartbeat hook");
        }
        break;
      case Unknown:
        break;
    }

    // Fire the thread to process async handlers
    itsAsyncThread = std::make_shared<boost::thread>(
        [this]()
        {
          Fmi::set_thread_name("sputnik-io");
          this->itsIoService.run();
        });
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

void Engine::status(std::ostream& out, bool full) const
{
  try
  {
    // Information about Broadcast
    out << "<h2>Broadcast Cluster Information</h2>\n\n";

    out << "<div>This server is ";
    switch (itsMode)
    {
      case Backend:
        out << "a BACKEND";
        break;
      case Frontend:
        out << "a FRONTEND";
        break;
      case Unknown:
        out << " in a UNINITIALIZED STATE";
        break;
    }
    out << "</div>";

    out << "<ul>" << '\n';
    out << "<li>Host: " << itsHostname << "</li>" << '\n';
    out << "<li>Comment: " << itsComment << "</li>" << '\n';
    if (full)
    {
      out << "<li>HTTP Interface: " << itsHttpAddress << ":" << itsHttpPort << "</li>" << '\n';
      out << "<li>Throttle Limit: " << itsThrottleLimit << "</li>" << '\n';
      out << "<li>Broadcast Interface: " << itsUdpListenerAddress << ":" << itsUdpListenerPort
          << '\n';
    }
    out << "</li>\n";
    out << "</ul>\n";

    if (itsMode == Backend)
    {
      // List backend services
      out << "<h3>Services currently provided by this backend server</h3>\n";

      // Read the URI list

      if (itsReactor == nullptr)
        out << "<div>List not available, Reactor not initialized</div>\n";
      else
      {
        const auto theHandlers = itsReactor->getURIMap();

        out << "<ol>\n";
        for (const auto& handler : theHandlers)
        {
          out << "<li>" << handler.first << "</li>\n";
        }
        out << "</ol>\n";
      }
    }
    else
    {
      // List frontend services
      out << "<h3>Services known by the frontend server</h3>\n";
      itsServices.status(out, full);
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Engine::setBackendAlive(const std::string& theHostName,
                             int thePort,
                             SmartMet::Spine::HTTP::ContentStreamer::StreamerStatus theStatus)
{
  try
  {
#ifdef MYDEBUG
    std::cout << "Backend connection to " << theHostName << ":" << thePort
              << " finished with status " << static_cast<int>(theStatus) << '\n';
#endif
    if (theStatus == SmartMet::Spine::HTTP::ContentStreamer::StreamerStatus::EXIT_OK)
    {
      if (!itsServices.queryBackendAlive(theHostName, thePort))
      {
        std::cout << Fmi::SecondClock::local_time() << " Backend " << theHostName << ":" << thePort
                  << " set alive\n";
      }

      itsServices.setBackendAlive(theHostName, thePort);
    }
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

std::unique_ptr<SmartMet::Spine::Table> Engine::backends(const std::string& service,
                                                         bool full) const
{
  try
  {
    return itsServices.backends(service, full);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Return backend list for given service or services
 */
// ----------------------------------------------------------------------

Services::BackendList Engine::getBackendList(const std::string& service) const
{
  try
  {
    return itsServices.getBackendList(service);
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

Services::BackendList Engine::getInfoRequestBackendList(const std::string& infoRequestName) const
{
  try
  {
    return itsServices.getInfoRequestBackendList(infoRequestName);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Return the URI with the http:// part
 */
// ----------------------------------------------------------------------

std::string Engine::URI() const
{
  try
  {
    std::ostringstream out;
    out << "http://" << itsHttpAddress << ':' << itsHttpPort;
    return out.str();
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Set an indefinite pause (unless further instructed)
 */
// ----------------------------------------------------------------------

void Engine::setPause()
{
  std::cout << Spine::log_time_str() << " *** Sputnik paused\n";
  itsPauseDeadLine = PAUSED_FOREVER;
}

// ----------------------------------------------------------------------
/*!
 * \brief Pause until given deadline (unless further instructed)
 */
// ----------------------------------------------------------------------

void Engine::setPauseUntil(const Fmi::DateTime& theDeadLine)
{
  std::cout << Spine::log_time_str() << " *** Sputnik paused until "
            << format_deadline(theDeadLine) << '\n';
  itsPauseDeadLine = theDeadLine.as_time_t();
}

// ----------------------------------------------------------------------
/*!
 * \brief Continue running immediately (unless paused again)
 */
// ----------------------------------------------------------------------

void Engine::setContinue()
{
  std::cout << Spine::log_time_str() << " *** Sputnik instructed to continue\n";
  itsPauseDeadLine = NOT_PAUSED;
}

// ----------------------------------------------------------------------
/*!
 * \brief Return the pause deadline, expiring the pause if the deadline has passed
 */
// ----------------------------------------------------------------------

std::time_t Engine::pauseDeadLine() const
{
  auto deadline = itsPauseDeadLine.load();

  if (deadline == NOT_PAUSED || deadline == PAUSED_FOREVER)
    return deadline;

  if (std::time(nullptr) < deadline)
    return deadline;

  // Deadline expired, continue. The pause state must not be cleared if it has been
  // changed by another thread in the meantime.

  if (itsPauseDeadLine.compare_exchange_strong(deadline, NOT_PAUSED))
    std::cout << Spine::log_time_str() << " *** Sputnik deadline expired, continuing\n";

  return NOT_PAUSED;
}

// ----------------------------------------------------------------------
/*!
 * \brief Return true if Sputnik is paused
 */
// ----------------------------------------------------------------------

bool Engine::isPaused() const
{
  return pauseDeadLine() != NOT_PAUSED;
}

}  // namespace Sputnik
}  // namespace Engine
}  // namespace SmartMet

// C language function to construct/destruct this dynamic C++ module
//  *** DO NOT TOUCH UNLESS YOU KNOW EXACTLY WAS YOU ARE DOING ***
extern "C" void* engine_class_creator(const char* configfile, void* /* user_data */)
{
  // Create a new instance of the required class
  return new SmartMet::Engine::Sputnik::Engine(configfile);
}

extern "C" const char* engine_name()
{
  // Return the name of this engine's human readable name
  return "Sputnik";
}
