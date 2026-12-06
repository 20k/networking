#include "networking_steam.hpp"
#define SOCKETS_STEAM

#ifdef NO_STEAM_SOCKETS
#undef SOCKETS_STEAM
#endif // NO_STEAM_SOCKETS

#ifdef SOCKETS_STEAM
#include <steamworks_sdk_163/sdk/public/steam/steam_api_flat.h>
#include <steamworks_sdk_163/sdk/public/steam/steam_gameserver.h>
#else
#define STEAMNETWORKINGSOCKETS_OPENSOURCE
//#define STEAMNETWORKINGSOCKETS_STATIC_LINK
#include <steamnetworkingsockets.h>
#include <isteamnetworkingutils.h>
#include <steamnetworkingsockets_flat.h>
#endif
#include <assert.h>
#include <flat_set>
#include <string_view>
#include <string>
#include <mutex>
#include <stdint.h>
#include <thread>
#include <atomic>
#include <iostream>
#include <zlib.h>

void networking2::connection_send_data::disconnect(uint64_t id)
{
    force_disconnection_list.push_back(id);
}

void networking2::connection_send_data::write_to(write_data&& dat)
{
    write_queue.push_back(std::move(dat));
}

namespace
{
    template<typename T>
    void move_append(T& dest, T&& source)
    {
        if(dest.empty())
            dest = std::move(source);
        else
            dest.insert(dest.end(),
                        std::make_move_iterator(source.begin()),
                        std::make_move_iterator(source.end()));
    }
}

using namespace networking2;

void global_on_status_changed(SteamNetConnectionStatusChangedCallback_t* info);

struct steam_network_server;

//this is such a capi-ism
steam_network_server* net = nullptr;

std::string compress(const std::string& in)
{
    z_stream strm;

    strm.zalloc = Z_NULL;
    strm.zfree = Z_NULL;
    strm.opaque = Z_NULL;

    int level = 9;

    int err = deflateInit(&strm, level);
    assert(err == Z_OK);

    std::string out;

    strm.next_in = (unsigned char*)(const_cast<char*>(in.data()));
    strm.avail_in = in.size();

    do {
        std::string intermediate;
        intermediate.resize(in.size());

        strm.avail_out = intermediate.size();
        strm.next_out = (unsigned char*)(const_cast<char*>(intermediate.data()));

        int err = deflate(&strm, 1);
        assert(err != Z_STREAM_ERROR);
        int have = intermediate.size() - strm.avail_out;

        out += std::string(intermediate.begin(), intermediate.begin() + have);
    } while(strm.avail_out == 0);

    (void)deflateEnd(&strm);

    return out;
}

std::optional<std::string> decompress(std::string_view in)
{
    z_stream strm;

    strm.zalloc = Z_NULL;
    strm.zfree = Z_NULL;
    strm.opaque = Z_NULL;
    strm.avail_in = 0;
    strm.next_in = Z_NULL;

    int err = inflateInit(&strm);
    assert(err == Z_OK);

    strm.next_in = (unsigned char*)(const_cast<char*>(in.data()));
    strm.avail_in = in.size();

    std::string out;

    do {
        std::string intermediate;
        intermediate.resize(std::max(in.size(), 1024ULL));

        strm.avail_out = intermediate.size();
        strm.next_out = (unsigned char*)(const_cast<char*>(intermediate.data()));

        int err = inflate(&strm, 1);

        if(err == Z_STREAM_ERROR)
        {
            (void)inflateEnd(&strm);
            return std::nullopt;
        }

        int have = intermediate.size() - strm.avail_out;

        out += std::string(intermediate.begin(), intermediate.begin() + have);
    } while(strm.avail_out == 0);

    (void)inflateEnd(&strm);

    return out;
}

template<typename T>
void set_shared_opts(ISteamNetworkingUtils* snu, T conn)
{
    //HSteamNetConnection or HSteamListenSocket

    ESteamNetworkingConfigScope scope = k_ESteamNetworkingConfig_Connection;

    if constexpr(std::is_same_v<T, HSteamListenSocket>)
    {
        scope = k_ESteamNetworkingConfig_ListenSocket;
    }

    int warning_type = k_ESteamNetworkingSocketsDebugOutputType_Error;

    SteamAPI_ISteamNetworkingUtils_SetConfigValue(snu, k_ESteamNetworkingConfig_LogLevel_AckRTT, scope, conn, k_ESteamNetworkingConfig_Int32, &warning_type);
    SteamAPI_ISteamNetworkingUtils_SetConfigValue(snu, k_ESteamNetworkingConfig_LogLevel_PacketDecode, scope, conn, k_ESteamNetworkingConfig_Int32, &warning_type);
    SteamAPI_ISteamNetworkingUtils_SetConfigValue(snu, k_ESteamNetworkingConfig_LogLevel_Message, scope, conn, k_ESteamNetworkingConfig_Int32, &warning_type);
    SteamAPI_ISteamNetworkingUtils_SetConfigValue(snu, k_ESteamNetworkingConfig_LogLevel_PacketGaps, scope, conn, k_ESteamNetworkingConfig_Int32, &warning_type);
    SteamAPI_ISteamNetworkingUtils_SetConfigValue(snu, k_ESteamNetworkingConfig_LogLevel_P2PRendezvous, scope, conn, k_ESteamNetworkingConfig_Int32, &warning_type);
}

struct network_base
{
    network_base(ISteamNetworkingSockets* sock, ISteamNetworkingUtils* snup) : sns(sock), snu(snup){}

    HSteamNetPollGroup poll_group;
    ISteamNetworkingSockets* sns = nullptr;
    ISteamNetworkingUtils* snu = nullptr;

    //std::flat_set<HSteamNetConnection> clients;

    std::mutex write_lock;
    std::vector<write_data> write_msgs;

    std::mutex read_lock;
    std::vector<read_data> read_msgs;

    std::mutex disconnect_lock;
    std::vector<uint64_t> force_disconnect;

    std::mutex new_disconnected_lock;
    std::vector<uint64_t> new_disconnected;
    std::flat_set<uint64_t> already_disconnected;

    std::mutex new_clients_lock;
    std::vector<uint64_t> new_clients;

    std::atomic_bool shutdown{false};
    std::jthread thrd;

    void start(bool is_server)
    {
        poll_group = SteamAPI_ISteamNetworkingSockets_CreatePollGroup(sns);
        assert(poll_group != k_HSteamNetPollGroup_Invalid);

        thrd = std::jthread([this, is_server]{
            while(!shutdown)
            {
                poll(is_server);
                bool any = send_all();
                any = receive_messages() || any;
                handle_disconnects();

                if(!any)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }

            send_all();
        });
    }

    void send_to(HSteamNetConnection conn, std::string_view data, bool unreliable)
    {
        EResult result = SteamAPI_ISteamNetworkingSockets_SendMessageToConnection(sns, conn, data.data(), data.size(),
                                                                                  unreliable ?
                                                                                  k_nSteamNetworkingSend_UnreliableNoNagle :
                                                                                  k_nSteamNetworkingSend_ReliableNoNagle, nullptr);
        //yeet connections if we fail to send a message for any reason
        //where that reason *isn't* that the connection is dead
        if(!unreliable)
        {
            bool disconnect = false;

            //disconnect
            if(result == k_EResultIgnored)
                disconnect = true;

            if(result == k_EResultInvalidParam)
                disconnect = true;

            if(result == k_EResultLimitExceeded)
                disconnect = true;

            if(disconnect)
            {
                std::lock_guard guard(disconnect_lock);
                force_disconnect.push_back((uint64_t)conn);
            }
        }
    }

    void add_disconnected(uint64_t id)
    {
        std::lock_guard guard(new_disconnected_lock);

        if(already_disconnected.count(id) > 0)
            return;

        already_disconnected.insert(id);
        new_disconnected.push_back(id);
    }

    void handle_disconnects()
    {
        std::vector<uint64_t> disconnects;

        {
            std::lock_guard guard(disconnect_lock);
            disconnects = std::move(force_disconnect);
            force_disconnect.clear();
        }

        for(uint64_t id : disconnects)
        {
            HSteamNetConnection conn = (HSteamNetConnection)id;
            SteamAPI_ISteamNetworkingSockets_CloseConnection(sns, conn, 0, nullptr, false);

            add_disconnected(id);

            //clients.erase((HSteamNetConnection)id);
        }
    }

    bool send_all()
    {
        std::vector<write_data> to_write;

        {
            std::lock_guard guard(write_lock);
            to_write = std::move(write_msgs);
            write_msgs.clear();
        }

        for(const write_data& d : to_write)
        {
            //printf("Sent Message %s\n", d.data.c_str());

            send_to((HSteamNetConnection)d.id, compress(d.data), d.unreliable);

            SteamAPI_ISteamNetworkingSockets_FlushMessagesOnConnection(sns, (HSteamNetConnection)d.id);
        }

        return to_write.size() > 0;
    }

    void send_bulk(networking2::connection_send_data&& to_send)
    {
        {
            std::lock_guard guard(write_lock);
            move_append(write_msgs, std::move(to_send.write_queue));
            to_send.write_queue.clear();
        }

        {
            std::lock_guard guard(disconnect_lock);
            move_append(force_disconnect, std::move(to_send.force_disconnection_list));
            to_send.force_disconnection_list.clear();
        }
    }

    void receive_bulk(networking2::connection_received_data& to_receive)
    {
        {
            std::lock_guard guard(read_lock);
            to_receive.read_queue = std::move(read_msgs);
            read_msgs.clear();
        }

        {
            std::lock_guard guard(new_disconnected_lock);
            to_receive.disconnected_clients = std::move(new_disconnected);
            new_disconnected.clear();
        }

        {
            std::lock_guard guard(new_clients_lock);
            to_receive.new_clients = std::move(new_clients);
            new_clients.clear();
        }
    }


    bool receive_messages()
    {
        constexpr int max_reads = 100;
        std::array<ISteamNetworkingMessage*, max_reads> messages;

        int num = SteamAPI_ISteamNetworkingSockets_ReceiveMessagesOnPollGroup(sns, poll_group, messages.data(), max_reads);

        assert(num >= 0);

        if(num == 0)
            return false;

        //printf("Receiving %i\n", num);

        for(int i=0; i < num; i++)
        {
            ISteamNetworkingMessage* message = messages[i];

            //assert(clients.find(message->m_conn) != clients.end());

            auto data_opt = decompress(std::string_view((char*)message->m_pData, message->m_cbSize));

            message->Release();

            if(data_opt == std::nullopt)
            {
                std::lock_guard guard(disconnect_lock);
                force_disconnect.push_back((uint64_t)message->m_conn);
                continue;
            }

            //printf("Got data %s\n", data.c_str());

            {
                std::lock_guard guard(read_lock);

                read_data& wd = read_msgs.emplace_back();
                wd.data = std::move(data_opt.value());
                wd.id = (uint64_t)message->m_conn;

                if(message->m_identityPeer.m_eType == k_ESteamNetworkingIdentityType_SteamID)
                    wd.csteam_id = message->m_identityPeer.GetSteamID64();

                //printf("Id %lli\n", wd.id);
            }
        }

        return true;
    }

    void poll(bool is_server)
    {
        SteamAPI_ISteamNetworkingSockets_RunCallbacks(sns);

        #ifdef SOCKETS_STEAM
        //surprise!
        if(is_server)
            SteamGameServer_RunCallbacks();
        else
            SteamAPI_RunCallbacks();
        #endif
    }

    void on_status_changed(SteamNetConnectionStatusChangedCallback_t* info)
    {
        switch(info->m_info.m_eState)
        {
            case k_ESteamNetworkingConnectionState_None:
                break;

            case k_ESteamNetworkingConnectionState_ClosedByPeer:
            case k_ESteamNetworkingConnectionState_ProblemDetectedLocally:
                //if(auto it = clients.find(info->m_hConn); it != clients.end())
                //    clients.erase(it);

                add_disconnected((uint64_t)info->m_hConn);

                SteamAPI_ISteamNetworkingSockets_CloseConnection(sns, info->m_hConn, 0, nullptr, false);
                break;

            case k_ESteamNetworkingConnectionState_Connecting:
                //assert(clients.find(info->m_hConn) == clients.end());

                if(SteamAPI_ISteamNetworkingSockets_AcceptConnection(sns, info->m_hConn) != k_EResultOK)
                {
                    SteamAPI_ISteamNetworkingSockets_CloseConnection(sns, info->m_hConn, 0, nullptr, false);
                    break;
                }

                if(!SteamAPI_ISteamNetworkingSockets_SetConnectionPollGroup(sns, info->m_hConn, poll_group))
                {
                    SteamAPI_ISteamNetworkingSockets_CloseConnection(sns, info->m_hConn, 0, nullptr, false);
                    break;
                }

                //clients.insert(info->m_hConn);

                {
                    std::lock_guard guard(new_clients_lock);
                    std::lock_guard guard2(new_disconnected_lock);

                    uint64_t id = info->m_hConn;

                    new_clients.push_back(id);
                    already_disconnected.erase(id);
                }

                break;

            case k_ESteamNetworkingConnectionState_Connected:
                break;

            default:
                break;
        }
    }

    void stop()
    {
        shutdown = true;
        thrd.join();

        SteamAPI_ISteamNetworkingSockets_DestroyPollGroup(sns, poll_group);
        poll_group = k_HSteamNetPollGroup_Invalid;
    }
};

//#define USE_IP

#ifndef SOCKETS_STEAM
#define USE_IP
#endif // SOCKETS_STEAM

void add_global_shared_opts(std::vector<SteamNetworkingConfigValue_t>& cfgs)
{
    /*{
        SteamNetworkingConfigValue_t& opt = cfgs.emplace_back();
        opt.SetInt32(k_ESteamNetworkingConfig_LogLevel_SDRRelayPings, k_ESteamNetworkingSocketsDebugOutputType_Error);
    }*/
}

struct steam_network_server : networking2::network_server
{
    network_base* base = nullptr;
    ISteamNetworkingSockets* sns = nullptr;
    HSteamListenSocket sock;

    steam_network_server(){}

    void host(const std::string& address, uint16_t port, uint16_t info_port, const std::string& steamid_token) override
    {
        printf("Preinit\n");

        #ifdef SOCKETS_STEAM
        SteamErrMsg msg = {};
        ESteamAPIInitResult result = SteamGameServer_InitEx(0, port, info_port, eServerModeAuthentication, "1.0.0.0", &msg);

        if(result != k_ESteamAPIInitResult_OK)
        {
            printf("Bad Init Result %i %s\n", result, msg);
        }

        assert(result == k_ESteamAPIInitResult_OK);

        ISteamGameServer* sgs = SteamAPI_SteamGameServer();

        SteamAPI_ISteamGameServer_LogOn(sgs, steamid_token.c_str());
        //SteamAPI_ISteamGameServer_LogOnAnonymous(sgs);

        while(!SteamAPI_ISteamGameServer_BLoggedOn(sgs)){}

        printf("Post login\n");

        assert(SteamAPI_ISteamGameServer_BLoggedOn(sgs));

        std::cout << "Server hosted steam ID " << SteamAPI_ISteamGameServer_GetSteamID(sgs) << " on port " << port << std::endl;

        sns = SteamAPI_SteamGameServerNetworkingSockets_SteamAPI();
        assert(sns);

        SteamAPI_ISteamNetworkingSockets_InitAuthentication(sns);

        SteamNetworkingIdentity sni;
        sni.Clear();

        assert(SteamAPI_ISteamNetworkingSockets_GetIdentity(sns, &sni));

        std::cout << "SNI Steam Id " << sni.GetSteamID64() << std::endl;

        ISteamNetworkingUtils* snu = SteamAPI_SteamNetworkingUtils_SteamAPI();
        assert(snu);
        #else
        SteamDatagramErrMsg errMsg;
        assert(GameNetworkingSockets_Init(nullptr, errMsg));

        sns = SteamAPI_SteamNetworkingSockets_v009();

        ISteamNetworkingUtils* snu = SteamAPI_SteamNetworkingUtils_v003();
        assert(snu);
        #endif

        base = new network_base(sns, snu);

        std::vector<SteamNetworkingConfigValue_t> cfgs;

        {
            SteamNetworkingConfigValue_t& opt = cfgs.emplace_back();
            opt.SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged, (void*)global_on_status_changed);
        }

        /*{
            SteamNetworkingConfigValue_t& opt = cfgs.emplace_back();
            opt.SetInt32(k_ESteamNetworkingConfig_IP_AllowWithoutAuth, 2);
        }*/

        {
            SteamNetworkingConfigValue_t& opt = cfgs.emplace_back();
            opt.SetInt32(k_ESteamNetworkingConfig_SendBufferSize, 512 * 1024 * 64);
        }

        {
            SteamNetworkingConfigValue_t& opt = cfgs.emplace_back();
            opt.SetInt32(k_ESteamNetworkingConfig_RecvBufferSize, 512 * 1024 * 64);
        }

        {
            SteamNetworkingConfigValue_t& opt = cfgs.emplace_back();
            opt.SetInt32(k_ESteamNetworkingConfig_RecvBufferMessages, 10000);
        }

        {
            SteamNetworkingConfigValue_t& opt = cfgs.emplace_back();
            opt.SetInt32(k_ESteamNetworkingConfig_SendRateMin, 16 * 1024 * 1024);
        }

        {
            SteamNetworkingConfigValue_t& opt = cfgs.emplace_back();
            opt.SetInt32(k_ESteamNetworkingConfig_SendRateMax, 16 * 1024 * 1024);
        }

        {
            SteamNetworkingConfigValue_t& opt = cfgs.emplace_back();
            opt.SetInt32(k_ESteamNetworkingConfig_TimeoutConnected, 10000);
        }

        add_global_shared_opts(cfgs);

        //#define LAG
        #ifdef LAG
        {
            int32_t data = 200;
            SteamAPI_ISteamNetworkingUtils_SetConfigValue(snu, k_ESteamNetworkingConfig_FakePacketLag_Send, k_ESteamNetworkingConfig_Global, 0, k_ESteamNetworkingConfig_Int32, &data);

            float pkt_loss = 20;
            SteamAPI_ISteamNetworkingUtils_SetConfigValue(snu, k_ESteamNetworkingConfig_FakePacketLoss_Send, k_ESteamNetworkingConfig_Global, 0, k_ESteamNetworkingConfig_Float, &pkt_loss);

            float pkt_reorder = 40;
            SteamAPI_ISteamNetworkingUtils_SetConfigValue(snu, k_ESteamNetworkingConfig_FakePacketReorder_Send, k_ESteamNetworkingConfig_Global, 0, k_ESteamNetworkingConfig_Float, &pkt_reorder);

            int reorder_ms = 20;
            SteamAPI_ISteamNetworkingUtils_SetConfigValue(snu, k_ESteamNetworkingConfig_FakePacketReorder_Time, k_ESteamNetworkingConfig_Global, 0, k_ESteamNetworkingConfig_Int32, &reorder_ms);
        }
        #endif // LAG

        #ifdef USE_IP
        SteamNetworkingIPAddr addr;
        addr.Clear();
        addr.SetIPv4(0, port);
        sock = SteamAPI_ISteamNetworkingSockets_CreateListenSocketIP(sns, addr, cfgs.size(), cfgs.data());
        #else
        sock = SteamAPI_ISteamNetworkingSockets_CreateListenSocketP2P(sns, 0, cfgs.size(), cfgs.data());
        #endif

        assert(sock != k_HSteamListenSocket_Invalid);

        set_shared_opts(snu, sock);

        base->start(true);

        #ifdef SOCKETS_STEAM
        printf("Started Networking Steam\n");

        SteamNetAuthenticationStatus_t details = {};
        ESteamNetworkingAvailability avail = SteamAPI_ISteamNetworkingSockets_GetAuthenticationStatus(sns, &details);

        //callbacks are pumped by base thread
        while(avail != k_ESteamNetworkingAvailability_Current)
            avail = SteamAPI_ISteamNetworkingSockets_GetAuthenticationStatus(sns, &details);

        assert(avail == k_ESteamNetworkingAvailability_Current);
        #endif
    }

    void send_bulk(networking2::connection_send_data&& to_send) override
    {
        base->send_bulk(std::move(to_send));
    }

    void receive_bulk(networking2::connection_received_data& to_receive) override
    {
        base->receive_bulk(to_receive);
    }

    ~steam_network_server()
    {
        base->stop();

        #ifdef SOCKETS_STEAM
        ISteamGameServer* sgs = SteamAPI_SteamGameServer();
        assert(sgs);
        #endif

        SteamAPI_ISteamNetworkingSockets_CloseListenSocket(sns, sock);

        #ifdef SOCKETS_STEAM
        SteamAPI_ISteamGameServer_LogOff(sgs);
        SteamGameServer_Shutdown();
        #else
        GameNetworkingSockets_Kill();
        #endif

        delete base;
        base = nullptr;
    }
};

void global_on_status_changed(SteamNetConnectionStatusChangedCallback_t* info)
{
    net->base->on_status_changed(info);
}

void client_global_on_status_changed(SteamNetConnectionStatusChangedCallback_t* info);

struct steam_network_client;

steam_network_client* client_net = nullptr;

struct steam_network_client : networking2::network_client
{
    std::atomic_bool client_connected{false};
    std::atomic_bool in_progress{false};
    ISteamNetworkingSockets* sns = nullptr;
    ISteamNetworkingUtils* snu = nullptr;
    HSteamNetConnection conn = k_HSteamNetConnection_Invalid;

    network_base* base = nullptr;
    bool has_steamapi = false;

    bool client_connected_to_server() override
    {
        return client_connected;
    }

    bool connection_in_progress() override
    {
        return in_progress;
    }

    void boot_steamapi(bool enable_relay)
    {
        if(has_steamapi)
            return;

        has_steamapi = true;

        #ifdef SOCKETS_STEAM
        SteamAPI_Init();
        sns = SteamAPI_SteamNetworkingSockets_SteamAPI();
        snu = SteamAPI_SteamNetworkingUtils_SteamAPI();
        #else
        SteamDatagramErrMsg errMsg = {};
        bool success = GameNetworkingSockets_Init(nullptr, errMsg);

        if(!success)
        {
            printf("Init error %s\n", errMsg);
            assert(false);
        }

        sns = SteamAPI_SteamNetworkingSockets_v009();
        snu = SteamAPI_SteamNetworkingUtils_v003();
        #endif

        #ifdef SOCKETS_STEAM
        if(enable_relay)
        {
            SteamAPI_ISteamNetworkingSockets_InitAuthentication(sns);

            SteamNetAuthenticationStatus_t details = {};
            ESteamNetworkingAvailability avail = SteamAPI_ISteamNetworkingSockets_GetAuthenticationStatus(sns, &details);

            while(avail != k_ESteamNetworkingAvailability_Current)
            {
                SteamAPI_RunCallbacks();
                avail = SteamAPI_ISteamNetworkingSockets_GetAuthenticationStatus(sns, &details);
            }

            assert(avail == k_ESteamNetworkingAvailability_Current);
            printf("I Am Authenticated On Steam Relay\n");
        }
        #endif
    }

    void connect(uint64_t csteam_id, uint16_t port, const std::string& address, bool force_ip) override
    {
        assert(conn == k_HSteamNetConnection_Invalid);

        boot_steamapi(!force_ip);

        if(base)
        {
            base->stop();
            //callbacks can no longer be pumped, as the socket callbacks are only pumped from the thread in base
            //steamapi callback pumping does not matter luckily
            //but do need to be aware for other steam system
            delete base;
            base = nullptr;
        }

        base = new network_base(sns, snu);

        SteamNetworkingIdentity sni;
        sni.Clear();

        std::cout << "Internal connecting to " << csteam_id << " address " << address << std::endl;

        sni.SetSteamID64(csteam_id);

        std::vector<SteamNetworkingConfigValue_t> cfgs;

        {
            SteamNetworkingConfigValue_t& opt = cfgs.emplace_back();
            opt.SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged, (void*)client_global_on_status_changed);
        }

        {
            SteamNetworkingConfigValue_t& opt = cfgs.emplace_back();
            opt.SetInt32(k_ESteamNetworkingConfig_P2P_Transport_ICE_Enable, 0);
        }

        {
            SteamNetworkingConfigValue_t& opt = cfgs.emplace_back();
            opt.SetInt32(k_ESteamNetworkingConfig_TimeoutInitial, 10000);
        }

        {
            SteamNetworkingConfigValue_t& opt = cfgs.emplace_back();
            opt.SetInt32(k_ESteamNetworkingConfig_TimeoutConnected, 10000);
        }

        if(force_ip)
        {
            SteamNetworkingConfigValue_t& opt = cfgs.emplace_back();
            opt.SetInt32(k_ESteamNetworkingConfig_IP_AllowWithoutAuth, 2);
        }

        add_global_shared_opts(cfgs);

        std::cout << "Connecting port " << port << std::endl;

        #ifdef USE_IP
        force_ip = true;
        #endif // USE_IP

        if(force_ip)
        {
            SteamNetworkingIPAddr addr;
            addr.Clear();
            assert(addr.ParseString(address.c_str()));
            addr.m_port = port;

            conn = SteamAPI_ISteamNetworkingSockets_ConnectByIPAddress(sns, addr, cfgs.size(), cfgs.data());
        }
        else
        {
            conn = SteamAPI_ISteamNetworkingSockets_ConnectP2P(sns, sni, 0, cfgs.size(), cfgs.data());
        }

        set_shared_opts(snu, conn);

        in_progress = true;

        base->start(false);
    }

    void send_bulk(networking2::connection_send_data&& to_send) override
    {
        if(!client_connected)
            return;

        for(write_data& d : to_send.write_queue)
            d.id = conn;

        base->send_bulk(std::move(to_send));
    }

    void receive_bulk(networking2::connection_received_data& to_receive) override
    {
        if(!client_connected)
            return;

        base->receive_bulk(to_receive);
    }

    void on_status_changed(SteamNetConnectionStatusChangedCallback_t* info)
    {
        switch(info->m_info.m_eState)
        {
            case k_ESteamNetworkingConnectionState_None:
                printf("None\n");
                break;

            case k_ESteamNetworkingConnectionState_ClosedByPeer:
            case k_ESteamNetworkingConnectionState_ProblemDetectedLocally:
                printf("Bad Connection\n");

                assert(info->m_hConn == conn || conn == k_HSteamNetConnection_Invalid);

                SteamAPI_ISteamNetworkingSockets_CloseConnection(sns, info->m_hConn, 0, nullptr, false);
                conn = k_HSteamNetConnection_Invalid;

                client_connected = false;
                in_progress = false;
                break;

            case k_ESteamNetworkingConnectionState_Connecting:
                printf("Connecting\n");

                assert(info->m_hConn == conn || conn == k_HSteamNetConnection_Invalid);

                if(!SteamAPI_ISteamNetworkingSockets_SetConnectionPollGroup(sns, info->m_hConn, base->poll_group))
                {
                    SteamAPI_ISteamNetworkingSockets_CloseConnection(sns, info->m_hConn, 0, nullptr, false);
                    conn = k_HSteamNetConnection_Invalid;
                    client_connected = false;
                    in_progress = false;
                    break;
                }

                printf("Set Poll Group\n");

                break;

            case k_ESteamNetworkingConnectionState_Connected:
                assert(info->m_hConn == conn || conn == k_HSteamNetConnection_Invalid);

                printf("Connected\n");
                client_connected = true;
                in_progress = false;

                break;

            default:
                break;
        }
    }

    void terminate() override
    {
        if(!base)
            return;

        base->stop();
        delete base;
        base = nullptr;
    }

    ~steam_network_client()
    {
        if(base)
            base->stop();

        SteamAPI_ISteamNetworkingSockets_CloseConnection(sns, conn, 0, nullptr, false);
    }
};

void client_global_on_status_changed(SteamNetConnectionStatusChangedCallback_t* info)
{
    client_net->on_status_changed(info);
}

networking2::network_server* start_network_server()
{
    assert(!net);

    net = new steam_network_server;
    return net;
}

networking2::network_client* start_network_client()
{
    assert(!client_net);
    client_net = new steam_network_client;
    return client_net;
}
