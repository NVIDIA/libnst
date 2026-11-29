// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <memory>
#ifndef NST_DISABLE_QUIC
#include <msquic.h>
#endif
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
#include "nst_defs.h"

namespace nst::qa
{
using namespace std::chrono_literals;
#ifndef NST_DISABLE_QUIC
inline constexpr std::string_view QUIC_ALPN = "nst-quic-v1";
#endif
inline constexpr auto WAIT_POLL_INTERVAL = 10ms;

class FileDescriptor
{
public:
    explicit FileDescriptor(int descriptor = -1)
        : _descriptor(descriptor)
    {
    }

    ~FileDescriptor()
    {
        Close();
    }

    FileDescriptor(const FileDescriptor &) = delete;
    FileDescriptor &operator=(const FileDescriptor &) = delete;

    FileDescriptor(FileDescriptor &&other) noexcept
        : _descriptor(std::exchange(other._descriptor, -1))
    {
    }

    FileDescriptor &operator=(FileDescriptor &&other) noexcept
    {
        if(this != &other)
        {
            Close();
            _descriptor = std::exchange(other._descriptor, -1);
        }
        return *this;
    }

    int Get() const
    {
        return _descriptor;
    }

    void Close() noexcept
    {
        if(_descriptor >= 0)
        {
            close(_descriptor);
            _descriptor = -1;
        }
    }

private:
    int _descriptor;
};

class ChildProcess
{
public:
    explicit ChildProcess(pid_t process)
        : _process(process)
    {
    }

    ~ChildProcess()
    {
        if(_process > 0)
        {
            static_cast<void>(kill(_process, SIGKILL));
            while(waitpid(_process, nullptr, 0) < 0 && errno == EINTR)
            {
            }
        }
    }

    ChildProcess(const ChildProcess &) = delete;
    ChildProcess &operator=(const ChildProcess &) = delete;
    ChildProcess(ChildProcess &&) = delete;
    ChildProcess &operator=(ChildProcess &&) = delete;

    pid_t Pid() const
    {
        return _process;
    }

    int WaitFor(std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for(;;)
        {
            int status = 0;
            const pid_t result = waitpid(_process, &status, WNOHANG);
            if(result == _process)
            {
                _process = -1;
                return status;
            }
            if(result < 0 && errno != EINTR)
                throw std::runtime_error("waitpid failed: " + std::string(strerror(errno)));
            if(std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("child process did not exit before timeout");
            std::this_thread::sleep_for(WAIT_POLL_INTERVAL);
        }
    }

private:
    pid_t _process;
};

struct BoundSocket
{
    FileDescriptor descriptor;
    uint16_t port = 0;
};

struct Pipe
{
    FileDescriptor read;
    FileDescriptor write;
};

#ifndef NST_DISABLE_QUIC
struct CertificateFiles
{
    std::filesystem::path directory;
    std::filesystem::path ca_certificate;
    std::filesystem::path server_certificate;
    std::filesystem::path server_key;
    std::filesystem::path client_certificate;
    std::filesystem::path client_key;

    ~CertificateFiles()
    {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }

    CertificateFiles(const CertificateFiles &) = delete;
    CertificateFiles &operator=(const CertificateFiles &) = delete;
    CertificateFiles(CertificateFiles &&) = default;
    CertificateFiles &operator=(CertificateFiles &&) = default;

    CertificateFiles() = default;
};

#endif

inline BoundSocket BindLoopback()
{
    FileDescriptor descriptor(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
    if(descriptor.Get() < 0)
        throw std::runtime_error("socket failed: " + std::string(strerror(errno)));

    const int receive_buffer_size = 1024 * 1024;
    if(setsockopt(descriptor.Get(), SOL_SOCKET, SO_RCVBUF, &receive_buffer_size, sizeof(receive_buffer_size)) < 0)
        throw std::runtime_error("setsockopt failed: " + std::string(strerror(errno)));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = 0;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if(bind(descriptor.Get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) < 0)
        throw std::runtime_error("bind failed: " + std::string(strerror(errno)));

    socklen_t length = sizeof(address);
    if(getsockname(descriptor.Get(), reinterpret_cast<sockaddr *>(&address), &length) < 0)
        throw std::runtime_error("getsockname failed: " + std::string(strerror(errno)));

    return BoundSocket{ std::move(descriptor), ntohs(address.sin_port) };
}

inline Pipe CreatePipe()
{
    int descriptors[2]{};
    if(pipe2(descriptors, O_CLOEXEC) < 0)
        throw std::runtime_error("pipe2 failed: " + std::string(strerror(errno)));
    return Pipe{ FileDescriptor(descriptors[0]), FileDescriptor(descriptors[1]) };
}

inline ChildProcess Spawn(const std::string &path, const std::vector<std::string> &arguments, int standard_error = -1, int standard_output = -1)
{
    std::vector<std::string> command;
    command.reserve(arguments.size() + 1);
    command.push_back(path);
    command.insert(command.end(), arguments.begin(), arguments.end());

    std::vector<char *> argv;
    argv.reserve(command.size() + 1);
    for(std::string &argument : command)
        argv.push_back(argument.data());
    argv.push_back(nullptr);

    const pid_t process = fork();
    if(process < 0)
        throw std::runtime_error("fork failed: " + std::string(strerror(errno)));
    if(process == 0)
    {
        if(standard_error >= 0 && dup2(standard_error, STDERR_FILENO) < 0)
            _exit(126);
        if(standard_output >= 0 && dup2(standard_output, STDOUT_FILENO) < 0)
            _exit(126);
        execv(path.c_str(), argv.data());
        _exit(127);
    }
    return ChildProcess(process);
}

#ifndef NST_DISABLE_QUIC
inline void RunOpenSsl(const std::vector<std::string> &arguments)
{
    FileDescriptor null_output(open("/dev/null", O_WRONLY | O_CLOEXEC));
    if(null_output.Get() < 0)
        throw std::runtime_error("failed to open /dev/null: " + std::string(strerror(errno)));
    ChildProcess process = Spawn(OPENSSL_EXECUTABLE_PATH, arguments, null_output.Get());
    const int status = process.WaitFor(10s);
    if(!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw std::runtime_error("openssl command failed");
}

inline CertificateFiles GenerateCertificates(const std::filesystem::path &parent = "/tmp")
{
    const std::string pattern = (parent / "nst-gateway-quic-XXXXXX").string();
    std::vector<char> directory_template(pattern.begin(), pattern.end());
    directory_template.push_back('\0');
    char *directory = mkdtemp(directory_template.data());
    if(directory == nullptr)
        throw std::runtime_error("mkdtemp failed: " + std::string(strerror(errno)));

    CertificateFiles files;
    files.directory = directory;
    files.ca_certificate = files.directory / "ca.pem";
    files.server_certificate = files.directory / "server.pem";
    files.server_key = files.directory / "server.key";
    files.client_certificate = files.directory / "client.pem";
    files.client_key = files.directory / "client.key";
    const std::filesystem::path ca_key = files.directory / "ca.key";
    const std::filesystem::path server_request = files.directory / "server.csr";
    const std::filesystem::path client_request = files.directory / "client.csr";

    RunOpenSsl({ "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", ca_key.string(), "-out", files.ca_certificate.string(), "-subj", "/CN=Nst Gateway Test CA", "-days", "1" });
    RunOpenSsl({ "req", "-new", "-newkey", "rsa:2048", "-nodes", "-keyout", files.server_key.string(), "-out", server_request.string(), "-subj", "/CN=localhost", "-addext",
        "subjectAltName=DNS:localhost,IP:127.0.0.1" });
    RunOpenSsl({ "x509", "-req", "-in", server_request.string(), "-CA", files.ca_certificate.string(), "-CAkey", ca_key.string(), "-CAcreateserial", "-out", files.server_certificate.string(), "-days",
        "1", "-copy_extensions", "copy" });
    RunOpenSsl({ "req", "-new", "-newkey", "rsa:2048", "-nodes", "-keyout", files.client_key.string(), "-out", client_request.string(), "-subj", "/CN=nst-gateway-client" });
    RunOpenSsl({ "x509", "-req", "-in", client_request.string(), "-CA", files.ca_certificate.string(), "-CAkey", ca_key.string(), "-CAcreateserial", "-out", files.client_certificate.string(), "-days",
        "1" });
    return files;
}

class QuicReceiver
{
public:
    QuicReceiver(const CertificateFiles &certificates, bool require_client_certificate, uint16_t port = 0, bool enable_packets = true, std::function<void(const uint8_t *, size_t)> on_datagram = {},
        bool enable_streams = false, bool pause_stream_reads = false)
        : _onDatagram(std::move(on_datagram))
        , _pauseStreamReads(pause_stream_reads)
    {
        try
        {
            QUIC_STATUS status = MsQuicOpen2(&_api);
            if(QUIC_FAILED(status))
                throw std::runtime_error("MsQuicOpen2 failed");

            const QUIC_REGISTRATION_CONFIG registration_config{ "nst_gateway_integration", QUIC_EXECUTION_PROFILE_LOW_LATENCY };
            status = _api->RegistrationOpen(&registration_config, &_registration);
            if(QUIC_FAILED(status))
                throw std::runtime_error("MsQuic RegistrationOpen failed");

            QUIC_SETTINGS settings{};
            if(enable_packets)
            {
                settings.DatagramReceiveEnabled = TRUE;
                settings.IsSet.DatagramReceiveEnabled = TRUE;
            }
            settings.PeerBidiStreamCount = enable_streams ? 1 : 0;
            settings.IsSet.PeerBidiStreamCount = TRUE;
            QUIC_BUFFER alpn{ static_cast<uint32_t>(QUIC_ALPN.size()), reinterpret_cast<uint8_t *>(const_cast<char *>(QUIC_ALPN.data())) };
            status = _api->ConfigurationOpen(_registration, &alpn, 1, &settings, sizeof(settings), nullptr, &_configuration);
            if(QUIC_FAILED(status))
                throw std::runtime_error("MsQuic ConfigurationOpen failed");

            QUIC_CERTIFICATE_FILE certificate_file{ certificates.server_key.c_str(), certificates.server_certificate.c_str() };
            QUIC_CREDENTIAL_CONFIG credentials{};
            credentials.Type = QUIC_CREDENTIAL_TYPE_CERTIFICATE_FILE;
            credentials.CertificateFile = &certificate_file;
            if(require_client_certificate)
            {
                credentials.Flags = static_cast<QUIC_CREDENTIAL_FLAGS>(
                    QUIC_CREDENTIAL_FLAG_REQUIRE_CLIENT_AUTHENTICATION | QUIC_CREDENTIAL_FLAG_SET_CA_CERTIFICATE_FILE | QUIC_CREDENTIAL_FLAG_USE_TLS_BUILTIN_CERTIFICATE_VALIDATION);
                credentials.CaCertificateFile = certificates.ca_certificate.c_str();
            }
            status = _api->ConfigurationLoadCredential(_configuration, &credentials);
            if(QUIC_FAILED(status))
                throw std::runtime_error("MsQuic ConfigurationLoadCredential failed");

            status = _api->ListenerOpen(_registration, &ListenerCallback, this, &_listener);
            if(QUIC_FAILED(status))
                throw std::runtime_error("MsQuic ListenerOpen failed");

            QUIC_ADDR address{};
            address.Ipv4.sin_family = AF_INET;
            address.Ipv4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            address.Ipv4.sin_port = htons(port);
            status = _api->ListenerStart(_listener, &alpn, 1, &address);
            if(QUIC_FAILED(status))
                throw std::runtime_error("MsQuic ListenerStart failed");

            uint32_t address_size = sizeof(address);
            status = _api->GetParam(_listener, QUIC_PARAM_LISTENER_LOCAL_ADDRESS, &address_size, &address);
            if(QUIC_FAILED(status))
                throw std::runtime_error("MsQuic listener address query failed");
            _port = ntohs(address.Ipv4.sin_port);
        }
        catch(...)
        {
            Cleanup();
            throw;
        }
    }

    ~QuicReceiver()
    {
        Cleanup();
    }

    QuicReceiver(const QuicReceiver &) = delete;
    QuicReceiver &operator=(const QuicReceiver &) = delete;

    uint16_t Port() const
    {
        return _port;
    }

    // Stream payloads are returned as individual, complete NST containers.
    std::vector<std::vector<uint8_t>> WaitForPackets(size_t count, std::chrono::milliseconds timeout)
    {
        std::unique_lock lock(_mutex);
        static_cast<void>(_condition.wait_for(lock, timeout, [this, count] { return _failure || _packets.size() >= count; }));
        if(_failure)
            std::rethrow_exception(_failure);
        return _packets;
    }

    size_t StreamCount()
    {
        std::scoped_lock lock(_mutex);
        return _streamCount;
    }

    bool WaitForOpenStreams(size_t count)
    {
        std::unique_lock lock(_mutex);
        return _condition.wait_for(lock, 5s, [this, count] { return _streams.size() == count; });
    }

    void CloseLatestConnection()
    {
        std::scoped_lock lock(_mutex);
        if(_streams.empty())
            throw std::runtime_error("no QUIC connection to close");
        // Under the mutex: its stream cannot complete, so the connection cannot be closed meanwhile.
        // Shutdown from this non-MsQuic thread is queued, never delivered inline.
        const HQUIC connection = static_cast<StreamContext *>(_api->GetContext(_streams.back()))->connection;
        _api->ConnectionShutdown(connection, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0);
    }

    void Disconnect()
    {
        CloseListener();
        _api->RegistrationShutdown(_registration, QUIC_CONNECTION_SHUTDOWN_FLAG_NONE, 0);
    }

    void CancelNextStreamReceive()
    {
        _cancelNextStreamReceive = true;
    }

    void ResumeStreamReads()
    {
        std::scoped_lock lock(_mutex);
        _pauseStreamReads = false;
        for(HQUIC stream : _streams)
        {
            if(QUIC_FAILED(_api->StreamReceiveSetEnabled(stream, TRUE)))
                throw std::runtime_error("failed to resume QUIC stream reads");
        }
    }

    void CheckFailure()
    {
        std::scoped_lock lock(_mutex);
        if(_failure)
            std::rethrow_exception(_failure);
    }

    // Sends one payload record on the latest stream, after the container header on that stream's first send.
    void SendOnStream(uint32_t iana_id, uint32_t payload_type_id, const std::vector<uint8_t> &body)
    {
        std::scoped_lock lock(_mutex);
        if(_streams.empty())
            throw std::runtime_error("no QUIC stream to send on");
        const HQUIC stream = _streams.back();
        auto &state = *static_cast<StreamContext *>(_api->GetContext(stream));
        auto send = std::make_unique<StreamSendContext>();
        if(!state.headerSent)
            send->bytes = { 'T', 'E', 'L', CONTAINER_VERSION };
        const PayloadHeader header{ iana_id, payload_type_id, static_cast<uint16_t>(body.size()) };
        const auto *header_bytes = reinterpret_cast<const uint8_t *>(&header);
        send->bytes.insert(send->bytes.end(), header_bytes, header_bytes + sizeof(header));
        send->bytes.insert(send->bytes.end(), body.begin(), body.end());
        send->buffer = QUIC_BUFFER{ static_cast<uint32_t>(send->bytes.size()), send->bytes.data() };
        if(QUIC_FAILED(_api->StreamSend(stream, &send->buffer, 1, QUIC_SEND_FLAG_NONE, send.get())))
            throw std::runtime_error("QUIC StreamSend failed");
        static_cast<void>(send.release());
        state.headerSent = true;
    }

private:
    struct StreamSendContext
    {
        QUIC_BUFFER buffer{};
        std::vector<uint8_t> bytes;
    };

    struct StreamContext
    {
        QuicReceiver &receiver;
        std::vector<uint8_t> pending;
        bool headerRead = false;
        bool headerSent = false;
        HQUIC connection;

        void Append(const uint8_t *data, size_t size)
        {
            pending.insert(pending.end(), data, data + size);
            size_t cursor = 0;
            if(!headerRead)
            {
                if(pending.size() < sizeof(ContainerHeader))
                    return;
                if(std::memcmp(pending.data(), NST_CONTAINER_ID.data(), NST_CONTAINER_ID.size()) != 0 || pending[3] != CONTAINER_VERSION)
                    throw std::runtime_error("invalid QUIC stream container header");
                headerRead = true;
                cursor = sizeof(ContainerHeader);
            }
            while(pending.size() - cursor >= sizeof(PayloadHeader))
            {
                const size_t length = static_cast<size_t>(pending[cursor + 8]) | (static_cast<size_t>(pending[cursor + 9]) << 8U);
                if(length == 0)
                    throw std::runtime_error("empty QUIC stream payload");
                const size_t record_size = sizeof(PayloadHeader) + length;
                if(pending.size() - cursor < record_size)
                    break;
                std::vector<uint8_t> packet{ 'T', 'E', 'L', CONTAINER_VERSION };
                packet.insert(packet.end(), pending.begin() + cursor, pending.begin() + cursor + record_size);
                receiver._packets.push_back(std::move(packet));
                cursor += record_size;
            }
            pending.erase(pending.begin(), pending.begin() + cursor);
        }
    };

    static QUIC_STATUS QUIC_API StreamCallback(HQUIC stream, void *context, QUIC_STREAM_EVENT *event)
    {
        auto &state = *static_cast<StreamContext *>(context);
        auto &receiver = state.receiver;
        if(event->Type == QUIC_STREAM_EVENT_RECEIVE)
        {
            if(receiver._cancelNextStreamReceive.exchange(false))
            {
                receiver._api->StreamShutdown(stream, QUIC_STREAM_SHUTDOWN_FLAG_ABORT, 1);
                return QUIC_STATUS_SUCCESS;
            }
            try
            {
                std::scoped_lock lock(receiver._mutex);
                if(receiver._pauseStreamReads)
                {
                    event->RECEIVE.TotalBufferLength = 0;
                    return QUIC_STATUS_SUCCESS;
                }
                for(uint32_t index = 0; index < event->RECEIVE.BufferCount; ++index)
                {
                    const QUIC_BUFFER &buffer = event->RECEIVE.Buffers[index];
                    state.Append(buffer.Buffer, buffer.Length);
                }
            }
            catch(...)
            {
                std::scoped_lock lock(receiver._mutex);
                receiver._failure = std::current_exception();
            }
            receiver._condition.notify_all();
        }
        else if(event->Type == QUIC_STREAM_EVENT_SEND_COMPLETE)
        {
            std::unique_ptr<StreamSendContext>(static_cast<StreamSendContext *>(event->SEND_COMPLETE.ClientContext)).reset();
        }
        else if(event->Type == QUIC_STREAM_EVENT_SHUTDOWN_COMPLETE)
        {
            std::unique_ptr<StreamContext> completed(static_cast<StreamContext *>(context));
            {
                std::scoped_lock lock(receiver._mutex);
                if(!completed->pending.empty() && !receiver._failure)
                    receiver._failure = std::make_exception_ptr(std::runtime_error("truncated QUIC stream container"));
                receiver._streams.erase(std::remove(receiver._streams.begin(), receiver._streams.end(), stream), receiver._streams.end());
            }
            receiver._condition.notify_all();
            receiver._api->StreamClose(stream);
        }
        return QUIC_STATUS_SUCCESS;
    }

    static QUIC_STATUS QUIC_API ListenerCallback(HQUIC, void *context, QUIC_LISTENER_EVENT *event)
    {
        auto &receiver = *static_cast<QuicReceiver *>(context);
        if(event->Type != QUIC_LISTENER_EVENT_NEW_CONNECTION)
            return QUIC_STATUS_SUCCESS;
        receiver._api->SetCallbackHandler(event->NEW_CONNECTION.Connection, reinterpret_cast<void *>(ConnectionCallback), &receiver);
        return receiver._api->ConnectionSetConfiguration(event->NEW_CONNECTION.Connection, receiver._configuration);
    }

    static QUIC_STATUS QUIC_API ConnectionCallback(HQUIC connection, void *context, QUIC_CONNECTION_EVENT *event)
    {
        auto &receiver = *static_cast<QuicReceiver *>(context);
        if(event->Type == QUIC_CONNECTION_EVENT_DATAGRAM_RECEIVED)
        {
            const QUIC_BUFFER &buffer = *event->DATAGRAM_RECEIVED.Buffer;
            try
            {
                std::scoped_lock lock(receiver._mutex);
                if(receiver._onDatagram)
                    receiver._onDatagram(buffer.Buffer, buffer.Length);
                else
                    receiver._packets.emplace_back(buffer.Buffer, buffer.Buffer + buffer.Length);
            }
            catch(...)
            {
                std::scoped_lock lock(receiver._mutex);
                receiver._failure = std::current_exception();
            }
            receiver._condition.notify_all();
        }
        else if(event->Type == QUIC_CONNECTION_EVENT_PEER_STREAM_STARTED)
        {
            try
            {
                auto state = std::make_unique<StreamContext>(StreamContext{ receiver, {}, false, false, connection });
                const HQUIC stream = event->PEER_STREAM_STARTED.Stream;
                receiver._api->SetCallbackHandler(stream, reinterpret_cast<void *>(StreamCallback), state.release());
                std::scoped_lock lock(receiver._mutex);
                receiver._streams.push_back(stream);
                ++receiver._streamCount;
            }
            catch(...)
            {
                std::scoped_lock lock(receiver._mutex);
                receiver._failure = std::current_exception();
            }
            receiver._condition.notify_all();
        }
        else if(event->Type == QUIC_CONNECTION_EVENT_SHUTDOWN_COMPLETE && !event->SHUTDOWN_COMPLETE.AppCloseInProgress)
        {
            receiver._api->ConnectionClose(connection);
        }
        return QUIC_STATUS_SUCCESS;
    }

    void CloseListener() noexcept
    {
        if(_listener == nullptr)
            return;
        _api->ListenerStop(_listener);
        _api->ListenerClose(_listener);
        _listener = nullptr;
    }

    void Cleanup() noexcept
    {
        if(_api == nullptr)
            return;
        CloseListener();
        if(_configuration != nullptr)
        {
            _api->ConfigurationClose(_configuration);
            _configuration = nullptr;
        }
        if(_registration != nullptr)
        {
            // The gateway shuts down silently; finish server connections now
            // rather than blocking RegistrationClose until their idle timeout.
            _api->RegistrationShutdown(_registration, QUIC_CONNECTION_SHUTDOWN_FLAG_SILENT, 0);
            _api->RegistrationClose(_registration);
            _registration = nullptr;
        }
        MsQuicClose(_api);
        _api = nullptr;
    }

    const QUIC_API_TABLE *_api = nullptr;
    HQUIC _registration = nullptr;
    HQUIC _configuration = nullptr;
    HQUIC _listener = nullptr;
    uint16_t _port = 0;
    std::mutex _mutex;
    std::condition_variable _condition;
    std::vector<std::vector<uint8_t>> _packets;
    std::function<void(const uint8_t *, size_t)> _onDatagram;
    std::exception_ptr _failure;
    bool _pauseStreamReads;
    std::vector<HQUIC> _streams;
    size_t _streamCount = 0;
    std::atomic<bool> _cancelNextStreamReceive{ false };
};

#endif

}
