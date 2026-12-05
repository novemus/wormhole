/*
 * Copyright (c) 2023 Novemus Band. All Rights Reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License").
 * You may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 * http://www.apache.org/licenses/LICENSE-2.0
 * 
 */

#include <wormhole/tunnel.h>
#include <wormhole/logger.h>
#include <boost/asio/ssl.hpp>
#include <boost/date_time/posix_time/posix_time_types.hpp>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <queue>

#ifdef _WIN32
#include <mstcpip.h>
#ifndef TCP_MAXRT
#define TCP_MAXRT 5
#endif
#else
#include <netinet/tcp.h>
#endif

#ifdef __APPLE__
#define TCP_KEEPIDLE TCP_KEEPALIVE
#endif

namespace wormhole {

struct tcp_timeouts_t 
{
#ifdef _WIN32
    ULONG keepalivetime;
    ULONG keepaliveinterval;
    DWORD maxrt;
#else
    int keepidle;
    int keepintvl;
    int keepcnt;
    unsigned int user_timeout;
#endif
};

bool calc_tcp_timeouts(tcp_timeouts_t& out)
{
    int32_t expected_sec = 30;
    try
    {
        const char *env = std::getenv("TUBUS_TCP_KEEPALIVE_TIMEOUT");
        if (env)
            expected_sec = std::stoi(env) / 1000;
    }
    catch (const std::exception& ex)
    {
        _err_ << ex.what();
    }

    if (expected_sec < 5)
        return false;

#ifdef _WIN32
    const int win_fixed_probes = 10; // In Windows Vista+ there are always 10 attempts
    ULONG target_ms = (ULONG)expected_sec * 1000;

    // We allocate ~25% of the time to 10 probes (minimum 200 ms per probe)
    ULONG interval_ms = (ULONG)round((target_ms * 0.25) / win_fixed_probes);
    if (interval_ms < 200)
        interval_ms = 200;

    ULONG probes_total_ms = interval_ms * win_fixed_probes;
    ULONG time_ms = (target_ms > probes_total_ms + 1000) 
                    ? (target_ms - probes_total_ms) 
                    : 1000;

    // +20% margin for data loss retransmissions (TCP_MAXRT is set in seconds)
    DWORD rto_margin = (DWORD)round(expected_sec * 0.2);
    if (rto_margin < 2)
        rto_margin = 2;

    out.keepalivetime = time_ms;
    out.keepaliveinterval = interval_ms;
    out.maxrt = (DWORD)expected_sec + rto_margin;
#else
    int keepcnt = 3;
    int keepintvl = (int)round((expected_sec * 0.2) / keepcnt);
    if (keepintvl < 1)
        keepintvl = 1;

    int keepidle = expected_sec - (keepintvl * keepcnt);
    if (keepidle < 1)
        keepidle = 1;

    int rto_margin = (int)round(expected_sec * 0.2);
    if (rto_margin < 2)
        rto_margin = 2;

    out.keepidle = keepidle;
    out.keepintvl = keepintvl;
    out.keepcnt = keepcnt;
    out.user_timeout = (unsigned int)(expected_sec + rto_margin) * 1000;
#endif
    return true;
}

template<bool accept, bool server> 
class ssl_tunnel : public tunnel, public std::enable_shared_from_this<ssl_tunnel<accept, server>>
{
    typedef boost::asio::ssl::stream<boost::asio::ip::tcp::socket> ssl_stream;
    typedef boost::asio::ip::tcp::acceptor tcp_acceptor;
    typedef boost::asio::ip::tcp::endpoint tcp_endpoint;
    typedef std::queue<std::pair<packet_ptr, callback>> defer_queue;

    enum status { s_none, s_half, s_open };

    boost::asio::io_context& m_io;
    boost::asio::io_context::strand m_strand;
    boost::asio::ssl::context m_ssl;
    boost::asio::deadline_timer m_timer;
    tcp_acceptor m_acceptor;
    ssl_stream m_stream;
    tcp_endpoint m_gateway;
    tcp_endpoint m_faraway;
    defer_queue m_wq;
    defer_queue m_rq;
    status m_status = status::s_none;

    void do_write(packet_ptr packet, const callback& handler) noexcept(true)
    {
        auto callback = [this, weak = this->weak_from_this(), handler](const boost::system::error_code& ec)
        {
            if (auto self = weak.lock())
            {
                if (!m_wq.empty())
                    m_wq.pop();

                if (!m_wq.empty())
                {
                    auto& next = m_wq.front();
                    do_write(next.first, next.second);
                }

                boost::asio::post(m_io, std::bind(handler, ec));
            }
            else
                handler(boost::asio::error::shut_down);
        };

        if (m_status != status::s_open)
        {
            boost::asio::post(m_io, std::bind(handler, boost::asio::error::shut_down));
            return;
        }

        boost::asio::async_write(m_stream, *packet, boost::asio::bind_executor(m_strand, [this, weak = this->weak_from_this(), packet, callback](const boost::system::error_code& ec, size_t size)
        {
            if (auto self = weak.lock())
            {
                if (ec)
                    boost::asio::post(m_strand, std::bind(callback, ec));
                else if (size != packet->size())
                    boost::asio::post(m_strand, std::bind(callback, boost::asio::error::message_size));
                else
                    boost::asio::post(m_strand, std::bind(callback, ec));
            }
            else
                callback(ec);
        }));
    }

    void do_read(packet_ptr packet, const callback& handler) noexcept(true)
    {
        auto callback = [this, weak = this->weak_from_this(), handler](const boost::system::error_code& ec)
        {
            if (auto self = weak.lock())
            {
                if (!m_rq.empty())
                    m_rq.pop();

                if (!m_rq.empty())
                {
                    auto& next = m_rq.front();
                    do_read(next.first, next.second);
                }

                boost::asio::post(m_io, std::bind(handler, ec));
            }
            else
                handler(boost::asio::error::shut_down);
        };

        if (m_status != status::s_open)
        {
            boost::asio::post(m_io, std::bind(handler, boost::asio::error::shut_down));
            return;
        }

        boost::asio::async_read(m_stream, packet->header(), boost::asio::bind_executor(m_strand, [this, weak = this->weak_from_this(), packet, callback](const boost::system::error_code& ec, size_t size)
        {
            if (auto self = weak.lock())
            {
                if (ec)
                    boost::asio::post(m_strand, std::bind(callback, ec));
                else if (size < packet::header_size || packet->capacity() > packet::max_payload_size)
                    boost::asio::post(m_strand, std::bind(callback, boost::asio::error::message_size));
                else
                {
                    packet->shrink(packet->capacity());
                    if (packet->capacity() == 0)
                    {
                        boost::asio::post(m_strand, std::bind(callback, ec));
                        return;
                    }

                    boost::asio::post(m_strand, [this, weak, packet, callback]()
                    {
                        if (auto self = weak.lock())
                        {
                            if (m_status == status::s_open)
                            {
                                boost::asio::async_read(m_stream, packet->payload(), boost::asio::bind_executor(m_strand, [this, weak, packet, callback](const boost::system::error_code& ec, size_t size)
                                {
                                    if (auto self = weak.lock())
                                    {
                                        if (ec)
                                            boost::asio::post(m_strand, std::bind(callback, ec));
                                        else if (size != packet->capacity())
                                            boost::asio::post(m_strand, std::bind(callback, boost::asio::error::message_size));
                                        else
                                            boost::asio::post(m_strand, std::bind(callback, ec));
                                    }
                                    else
                                        callback(ec);
                                }));
                            }
                            else
                                boost::asio::post(m_strand, std::bind(callback, boost::asio::error::shut_down));
                        }
                        else
                            callback(boost::asio::error::shut_down);
                    });
                }
            }
            else
                callback(boost::asio::error::shut_down);
        }));
    }

    void do_accept(const callback& handler, const boost::posix_time::ptime& deadline) noexcept(true)
    {
        if (m_stream.next_layer().is_open())
        {
            boost::system::error_code ec;
            m_stream.next_layer().close(ec);
        }

        if (!deadline.is_not_a_date_time())
        {
            try
            {
                m_acceptor.open(m_gateway.protocol());
                m_acceptor.set_option(boost::asio::socket_base::reuse_address(true));
                m_acceptor.bind(m_gateway);
                m_acceptor.listen();
            }
            catch(const boost::system::system_error& ex)
            {
                boost::asio::post(m_io, std::bind(handler, ex.code()));
                return;
            }

            m_timer.expires_at(deadline);
            m_timer.async_wait(boost::asio::bind_executor(m_strand, [this, weak = this->weak_from_this()](const boost::system::error_code& error)
            {
                if (!error)
                {
                    if (auto self = weak.lock())
                    {
                        boost::system::error_code ec;
                        m_acceptor.close(ec);
                    }
                }
            }));
        }

        m_acceptor.async_accept(m_stream.next_layer(), boost::asio::bind_executor(m_strand, [this, weak = this->weak_from_this(), handler](const boost::system::error_code& err)
        {
            if (auto self = weak.lock())
            {
                auto expected = [&]()
                {
                    auto actual = m_stream.next_layer().remote_endpoint();

                    if (m_faraway.port() != 0 && m_faraway.port() != actual.port())
                        return false;
                    if (!m_faraway.address().is_unspecified() && m_faraway.address() != actual.address())
                        return false;

                    return true;
                };

                if (err || expected())
                {
                    if (!err)
                    {
                        set_keepalive_time();

                        auto role = server ? boost::asio::ssl::stream_base::server : boost::asio::ssl::stream_base::client;
                        m_stream.async_handshake(role, boost::asio::bind_executor(m_strand, [this, weak, handler](const boost::system::error_code& err)
                        {
                            if (auto self = weak.lock())
                            {
                                m_status = status::s_open;
                                boost::asio::post(m_io, std::bind(handler, err));
                            }
                            else
                                handler(err);
                        }));
                    }
                    else
                        boost::asio::post(m_io, std::bind(handler, err));

                    boost::system::error_code ec;
                    m_timer.cancel(ec);
                    m_acceptor.close(ec);
                }
                else
                {
                    boost::asio::post(m_strand, [this, weak, handler]()
                    {
                        if (auto self = weak.lock())
                        {
                            if (m_status == status::s_none)
                                handler(boost::asio::error::operation_aborted);
                            else
                                do_accept(handler, boost::posix_time::ptime());
                        }
                        else
                            handler(boost::asio::error::operation_aborted);
                    });
                }
            }
            else
                handler(boost::asio::error::operation_aborted);
        }));
    }

    void do_connect(const callback& handler, const boost::posix_time::ptime& deadline) noexcept(true)
    {
        if (m_stream.next_layer().is_open())
        {
            boost::system::error_code ec;
            m_stream.next_layer().close(ec);
        }

        try
        {
            m_stream.next_layer().open(m_gateway.protocol());
            m_stream.next_layer().set_option(boost::asio::socket_base::reuse_address(true));
            m_stream.next_layer().bind(m_gateway);
        }
        catch(const boost::system::system_error& ex)
        {
            boost::asio::post(m_io, std::bind(handler, ex.code()));
            return;
        }

        m_stream.next_layer().async_connect(m_faraway, boost::asio::bind_executor(m_strand, [this, weak = this->weak_from_this(), handler, deadline](const boost::system::error_code& err)
        {
            if (auto self = weak.lock())
            {
                if (err != boost::asio::error::connection_refused || boost::posix_time::microsec_clock::universal_time() > deadline)
                {
                    if (!err)
                    {
                        set_keepalive_time();
 
                        auto role = server ? boost::asio::ssl::stream_base::server : boost::asio::ssl::stream_base::client;
                        m_stream.async_handshake(role, boost::asio::bind_executor(m_strand, [this, weak, handler](const boost::system::error_code& err)
                        {
                            if (auto self = weak.lock())
                            {
                                m_status = status::s_open;
                                boost::asio::post(m_io, std::bind(handler, err));
                            }
                            else
                                handler(err);
                        }));
                    }
                    else
                        boost::asio::post(m_io, std::bind(handler, err));
                }
                else if (m_status == status::s_none)
                {
                    boost::asio::post(m_io, std::bind(handler, boost::asio::error::operation_aborted));
                }
                else
                {
                    m_timer.expires_from_now(boost::posix_time::seconds(1));
                    m_timer.async_wait(boost::asio::bind_executor(m_strand, [this, weak, handler, deadline](const boost::system::error_code& err)
                    {
                        if (auto self = weak.lock())
                        {
                            if (!err)
                            {
                                if (m_status == status::s_none)
                                    boost::asio::post(m_io, std::bind(handler, boost::asio::error::operation_aborted));
                                else
                                    do_connect(handler, boost::posix_time::ptime());
                            }
                            else
                                boost::asio::post(m_io, std::bind(handler, err));
                        }
                        else
                            handler(boost::asio::error::operation_aborted);
                    }));
                }
            }
            else
                handler(boost::asio::error::operation_aborted);
        }));
    }

    void set_keepalive_time()
    {
        tcp_timeouts_t timeouts;
        if (!calc_tcp_timeouts(timeouts))
            return;

        boost::system::error_code ec;
        m_stream.next_layer().set_option(boost::asio::socket_base::keep_alive(true), ec);
        if (ec)
            _err_ << "set_option keepalive: " << ec.message();

        auto socket = m_stream.next_layer().native_handle();

#ifdef _WIN32
        tcp_keepalive keepalive;
        keepalive.onoff = 1;
        keepalive.keepalivetime = timeouts.keepalivetime;
        keepalive.keepaliveinterval = timeouts.keepaliveinterval;

        DWORD returned = 0;
        if (WSAIoctl(socket, SIO_KEEPALIVE_VALS, &keepalive, sizeof(keepalive), NULL, 0, &returned, NULL, NULL) == SOCKET_ERROR)
            _err_ << "WSAIoctl keepalive: " << WSAGetLastError();

        // Caps retransmission of unacknowledged data. Keepalive probes do not run while such data is outstanding.
        if (setsockopt(socket, IPPROTO_TCP, TCP_MAXRT, (const char*)&timeouts.maxrt, sizeof(timeouts.maxrt)) == SOCKET_ERROR)
            _err_ << "setsockopt maxrt: " << WSAGetLastError();
#else
        auto set_sockopt = [socket](int option, int value, const char* name)
        {
            if (setsockopt(socket, IPPROTO_TCP, option, &value, sizeof(value)) != 0)
                _err_ << "setsockopt " << name << ": " << std::strerror(errno);
        };

        set_sockopt(TCP_KEEPIDLE, timeouts.keepidle, "keepidle");
        set_sockopt(TCP_KEEPINTVL, timeouts.keepintvl, "keepintvl");
        set_sockopt(TCP_KEEPCNT, timeouts.keepcnt, "keepcnt");
#ifdef TCP_USER_TIMEOUT
        // Milliseconds transmitted data may stay unacknowledged. Also aborts an idle connection after the first unanswered probe.
        set_sockopt(TCP_USER_TIMEOUT, timeouts.user_timeout, "user_timeout");
#endif
#endif
    }

    static boost::asio::ssl::context make_ssl_context(const security::privacy& crypto) noexcept(true)
    {
        boost::asio::ssl::context ssl(boost::asio::ssl::context::sslv23);
        if (server)
            ssl.set_options(boost::asio::ssl::context::default_workarounds | boost::asio::ssl::context::sslv23_server);
        else
            ssl.set_options(boost::asio::ssl::context::default_workarounds | boost::asio::ssl::context::sslv23_client);

        if (!crypto.cert.empty() && !crypto.key.empty())
        {
            ssl.use_certificate_file(crypto.cert, boost::asio::ssl::context::pem);
            ssl.use_private_key_file(crypto.key, boost::asio::ssl::context::pem);
        }

        if (!crypto.ca.empty())
        {
            if (server)
                ssl.set_verify_mode(boost::asio::ssl::verify_peer | boost::asio::ssl::verify_fail_if_no_peer_cert | boost::asio::ssl::verify_client_once);
            else
                ssl.set_verify_mode(boost::asio::ssl::verify_peer | boost::asio::ssl::verify_fail_if_no_peer_cert);
            ssl.load_verify_file(crypto.ca);
        }

        return std::move(ssl);
    }

public:

    ssl_tunnel(boost::asio::io_context& io, const tcp_endpoint& gateway, const tcp_endpoint& faraway, const security::privacy& crypto)
        : m_io(io)
        , m_strand(io)
        , m_ssl(make_ssl_context(crypto))
        , m_timer(io)
        , m_acceptor(io)
        , m_stream(io, m_ssl)
        , m_gateway(gateway)
        , m_faraway(faraway)
    {
    }

    void open(const callback& handler) noexcept(true) override
    {
        boost::asio::post(m_strand, [this, weak = this->weak_from_this(), handler]()
        {
            if (auto self = weak.lock())
            {
                if (m_status == status::s_none)
                {
                    m_status = status::s_half;
                    auto deadline = boost::posix_time::microsec_clock::universal_time() + boost::posix_time::seconds(10);
                    if (accept)
                        do_accept(handler, deadline);
                    else
                        do_connect(handler, deadline);
                }
                else
                    handler(boost::asio::error::already_started); 
            }
            else
                handler(boost::asio::error::operation_aborted);
        });
    }

    void close(const callback& handler) noexcept(true) override
    {
        boost::asio::post(m_strand, [this, weak = this->weak_from_this(), handler]()
        {
            boost::system::error_code ec;
            if (auto self = weak.lock())
            {
                if (m_status == status::s_open)
                {
                    m_status = status::s_none;
                    m_stream.next_layer().cancel(ec);

                    m_timer.expires_from_now(boost::posix_time::seconds(1));
                    m_timer.async_wait(boost::asio::bind_executor(m_strand, [this, weak](const boost::system::error_code& err)
                    {
                        if (auto self = weak.lock())
                        {
                            boost::system::error_code ec;
                            m_stream.next_layer().close(ec);
                        }
                    }));

                    m_stream.async_shutdown(boost::asio::bind_executor(m_strand, [this, weak, handler](const boost::system::error_code& err)
                    {
                        if (auto self = weak.lock())
                        {
                            boost::system::error_code ec;
                            m_timer.cancel(ec);
                            m_stream.next_layer().close(ec);
                        }
                        handler(err);
                    }));
                    return;
                }

                if (m_status == status::s_half)
                {
                    m_timer.cancel(ec);
                    m_acceptor.close(ec);
                    m_stream.next_layer().close(ec);
                    m_status = status::s_none;
                }
            }

            handler(ec);
        });
    }

    void send(packet_ptr packet, const callback& handler) noexcept(true) override
    {
        boost::asio::post(m_strand, [this, weak = this->weak_from_this(), packet, handler]()
        {
            if (auto self = weak.lock())
            {
                if (m_status == status::s_open)
                {
                    m_wq.emplace(packet, handler);
                    if (m_wq.size() == 1)
                        do_write(packet, handler);
                    return;
                }
            }
            handler(boost::asio::error::not_connected);
        });
    }

    void receive(packet_ptr packet, const callback& handler) noexcept(true) override
    {
        boost::asio::post(m_strand, [this, weak = this->weak_from_this(), packet, handler]()
        {
            if (auto self = weak.lock())
            {
                if (m_status == status::s_open)
                {
                    m_rq.emplace(packet, handler);
                    if (m_rq.size() == 1)
                        do_read(packet, handler);
                    return;
                }
            }
            handler(boost::asio::error::not_connected);
        });
    }
};

std::shared_ptr<tunnel> create_ssl_tunnel(
    boost::asio::io_context& io, const tcp_endpoint& gateway, const tcp_endpoint& faraway, bool accept, bool server, const security::privacy& crypto) noexcept(true)
{
    _dbg_ << "create ssl tunnel: gateway=" << gateway << " faraway=" << faraway << " accept=" << accept << " server=" << server << " crypto=" << static_cast<bool>(crypto.cert.c_str());

    if (accept)
    {
        return server 
            ? std::shared_ptr<tunnel>(new ssl_tunnel<true, true>(io, gateway, faraway, crypto))
            : std::shared_ptr<tunnel>(new ssl_tunnel<true, false>(io, gateway, faraway, crypto));
    }
    return server 
            ? std::shared_ptr<tunnel>(new ssl_tunnel<false, true>(io, gateway, faraway, crypto))
            : std::shared_ptr<tunnel>(new ssl_tunnel<false, false>(io, gateway, faraway, crypto));
}

}
