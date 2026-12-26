// Copyright (c) 8888 Satoshi Nakamoto
// Copyright (c) 8888 The Bitcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.


#include "db.h"
#include "net.h"
#include "init.h"
#include "strlcpy.h"
#include "addrman.h"
#include "ui_interface.h"

#ifdef WIN32
#include <string.h>
#endif

#include <algorithm>
#include <functional>
#include <limits>

#include <boost/thread/condition_variable.hpp>
#include <boost/thread/mutex.hpp>
#include <boost/chrono/duration.hpp>

// Defined further down, next to the message handler it wakes
static void WakeMessageHandler();

#ifdef USE_UPNP
#include <miniupnpc/miniwget.h>
#include <miniupnpc/miniupnpc.h>
#include <miniupnpc/upnpcommands.h>
#include <miniupnpc/upnperrors.h>
#endif

using namespace std;
using namespace boost;

static const int MAX_OUTBOUND_CONNECTIONS = 8;
// Most inbound connections accepted from one IP address (local ones excepted)
static const int MAX_INBOUND_PER_IP = 2;

void ThreadMessageHandler2(void* parg);
void ThreadSocketHandler2(void* parg);
void ThreadOpenConnections2(void* parg);
void ThreadOpenAddedConnections2(void* parg);
#ifdef USE_UPNP
void ThreadMapPort2(void* parg);
#endif
void ThreadDNSAddressSeed2(void* parg);


struct LocalServiceInfo {
    int nScore;
    int nPort;
};

//
// Global state variables
//
bool fClient = false;
bool fDiscover = true;
bool fUseUPnP = false;
uint64_t nLocalServices = (fClient ? 0 : NODE_NETWORK);
static CCriticalSection cs_mapLocalHost;
static map<CNetAddr, LocalServiceInfo> mapLocalHost;
static bool vfReachable[NET_MAX] = {};
static bool vfLimited[NET_MAX] = {};
static CNode* pnodeLocalHost = NULL;
CAddress addrSeenByPeer(CService("", 0), nLocalServices);
uint64_t nLocalHostNonce = 0;
boost::array<int, THREAD_MAX> vnThreadsRunning;
static std::vector<SOCKET> vhListenSocket;
CAddrMan addrman;

vector<CNode*> vNodes;
CCriticalSection cs_vNodes;
map<CInv, CDataStream> mapRelay;
deque<pair<int64_t, CInv> > vRelayExpiration;
CCriticalSection cs_mapRelay;
map<CInv, int64_t> mapAlreadyAskedFor;

// The peer we're downloading the block chain from (NULL if none). Only one
// peer is asked for the chain at a time; others still announce new blocks.
// Changed only while holding cs_vNodes.
static CNode* pnodeSync = NULL;

static deque<string> vOneShots;
CCriticalSection cs_vOneShots;

set<CNetAddr> setservAddNodeAddresses;
CCriticalSection cs_setservAddNodeAddresses;

static CSemaphore *semOutbound = NULL;

void AddOneShot(string strDest)
{
    LOCK(cs_vOneShots);
    vOneShots.push_back(strDest);
}

unsigned short GetListenPort()
{
    return (unsigned short)(GetArg("-port", GetDefaultPort()));
}

void CNode::PushGetBlocks(CBlockIndex* pindexBegin, uint256 hashEnd)
{
    // Filter out duplicate requests
    if (pindexBegin == pindexLastGetBlocksBegin && hashEnd == hashLastGetBlocksEnd)
        return;
    pindexLastGetBlocksBegin = pindexBegin;
    hashLastGetBlocksEnd = hashEnd;
    nLastGetBlocksTime = GetTime();

    PushMessage("getblocks", CBlockLocator(pindexBegin), hashEnd);
}

// find 'best' local address for a particular peer
bool GetLocal(CService& addr, const CNetAddr *paddrPeer)
{
    if (fNoListen)
        return false;

    int nBestScore = -1;
    int nBestReachability = -1;
    {
        LOCK(cs_mapLocalHost);
        for (map<CNetAddr, LocalServiceInfo>::iterator it = mapLocalHost.begin(); it != mapLocalHost.end(); it++)
        {
            int nScore = (*it).second.nScore;
            int nReachability = (*it).first.GetReachabilityFrom(paddrPeer);
            if (nReachability > nBestReachability || (nReachability == nBestReachability && nScore > nBestScore))
            {
                addr = CService((*it).first, (*it).second.nPort);
                nBestReachability = nReachability;
                nBestScore = nScore;
            }
        }
    }
    return nBestScore >= 0;
}

// get best local address for a particular peer as a CAddress
CAddress GetLocalAddress(const CNetAddr *paddrPeer)
{
    CAddress ret(CService("0.0.0.0",0),0);
    CService addr;
    if (GetLocal(addr, paddrPeer))
    {
        ret = CAddress(addr);
        ret.nServices = nLocalServices;
        ret.nTime = GetAdjustedTime();
    }
    return ret;
}

bool RecvLine(SOCKET hSocket, string& strLine)
{
    strLine = "";
    while (true)
    {
        char c;
        int nBytes = recv(hSocket, &c, 1, 0);
        if (nBytes > 0)
        {
            if (c == '\n')
                continue;
            if (c == '\r')
                return true;
            strLine += c;
            if (strLine.size() >= 9000)
                return true;
        }
        else if (nBytes <= 0)
        {
            if (fShutdown)
                return false;
            if (nBytes < 0)
            {
                int nErr = WSAGetLastError();
                if (nErr == WSAEMSGSIZE)
                    continue;
                if (nErr == WSAEWOULDBLOCK || nErr == WSAEINTR || nErr == WSAEINPROGRESS)
                {
                    MilliSleep(10);
                    continue;
                }
            }
            if (!strLine.empty())
                return true;
            if (nBytes == 0)
            {
                // socket closed
                printf("socket closed\n");
                return false;
            }
            else
            {
                // socket error
                int nErr = WSAGetLastError();
                printf("recv failed: %d\n", nErr);
                return false;
            }
        }
    }
}

// used when scores of local addresses may have changed
// pushes better local address to peers
void static AdvertizeLocal()
{
    LOCK(cs_vNodes);
    BOOST_FOREACH(CNode* pnode, vNodes)
    {
        if (pnode->fSuccessfullyConnected)
        {
            CAddress addrLocal = GetLocalAddress(&pnode->addr);
            if (addrLocal.IsRoutable() && (CService)addrLocal != (CService)pnode->addrLocal)
            {
                pnode->PushAddress(addrLocal);
                pnode->addrLocal = addrLocal;
            }
        }
    }
}

void SetReachable(enum Network net, bool fFlag)
{
    LOCK(cs_mapLocalHost);
    vfReachable[net] = fFlag;
    if (net == NET_IPV6 && fFlag)
        vfReachable[NET_IPV4] = true;
}

// learn a new local address
bool AddLocal(const CService& addr, int nScore)
{
    if (!addr.IsRoutable())
        return false;

    if (!fDiscover && nScore < LOCAL_MANUAL)
        return false;

    if (IsLimited(addr))
        return false;

    printf("AddLocal(%s,%i)\n", addr.ToString().c_str(), nScore);

    {
        LOCK(cs_mapLocalHost);
        bool fAlready = mapLocalHost.count(addr) > 0;
        LocalServiceInfo &info = mapLocalHost[addr];
        if (!fAlready || nScore >= info.nScore) {
            info.nScore = nScore + (fAlready ? 1 : 0);
            info.nPort = addr.GetPort();
        }
        SetReachable(addr.GetNetwork());
    }

    AdvertizeLocal();

    return true;
}

bool AddLocal(const CNetAddr &addr, int nScore)
{
    return AddLocal(CService(addr, GetListenPort()), nScore);
}

/** Make a particular network entirely off-limits (no automatic connects to it) */
void SetLimited(enum Network net, bool fLimited)
{
    if (net == NET_UNROUTABLE)
        return;
    LOCK(cs_mapLocalHost);
    vfLimited[net] = fLimited;
}

bool IsLimited(enum Network net)
{
    LOCK(cs_mapLocalHost);
    return vfLimited[net];
}

bool IsLimited(const CNetAddr &addr)
{
    return IsLimited(addr.GetNetwork());
}

/** vote for a local address */
bool SeenLocal(const CService& addr)
{
    {
        LOCK(cs_mapLocalHost);
        if (mapLocalHost.count(addr) == 0)
            return false;
        mapLocalHost[addr].nScore++;
    }

    AdvertizeLocal();

    return true;
}

/** check whether a given address is potentially local */
bool IsLocal(const CService& addr)
{
    LOCK(cs_mapLocalHost);
    return mapLocalHost.count(addr) > 0;
}

/** check whether a given address is in a network we can probably connect to */
bool IsReachable(const CNetAddr& addr)
{
    LOCK(cs_mapLocalHost);
    enum Network net = addr.GetNetwork();
    return vfReachable[net] && !vfLimited[net];
}

bool IsReachable(enum Network net)
{
    LOCK(cs_mapLocalHost);
    return vfReachable[net] && !vfLimited[net];
}

// Learning our public address from our peers
//
// Every peer tells us, in its version message, the address it sees us at.
// Behind a home router no local interface has the public address, so without
// UPnP or -externalip we would never know it, and we would rarely advertise
// ourselves, so other wallets have a hard time finding us. (This used to ask
// checkip.dyndns.org at a hard-coded old IP address; this does the same job
// without a website.)
//
// One peer could lie, so an address is only taken once outbound peers in at
// least PEER_LOCAL_MIN_VOTES different network groups (/16s) report it. It is
// stored with our listen port, not the outgoing port the peer saw. If our
// public IP changes later, the new one replaces it the same way.
static const unsigned int PEER_LOCAL_MIN_VOTES = 2;
static const unsigned int PEER_LOCAL_MAX_CANDIDATES = 64;
static CCriticalSection cs_peerLocal;
static map<CNetAddr, set<vector<unsigned char> > > mapPeerLocalVotes;
static CNetAddr addrPeerLocal;          // address currently learned from peers
static bool fPeerLocalOwned = false;    // true if we added it to mapLocalHost
static bool fLocalAddressChanged = false;

bool LearnLocalFromPeer(CNode* pnode, const CAddress& addrMe)
{
    if (!fDiscover || pnode->fInbound)
        return false;
    if (!pnode->addr.IsRoutable() || !addrMe.IsRoutable() || IsLimited(addrMe))
        return false;

    CNetAddr ip(addrMe);
    CNetAddr addrOld;
    bool fRemoveOld = false;
    {
        LOCK(cs_peerLocal);
        if (addrPeerLocal.IsValid() && ip == addrPeerLocal)
            return false;
        if (mapPeerLocalVotes.size() >= PEER_LOCAL_MAX_CANDIDATES && !mapPeerLocalVotes.count(ip))
            mapPeerLocalVotes.clear();
        set<vector<unsigned char> >& setVoters = mapPeerLocalVotes[ip];
        setVoters.insert(pnode->addr.GetGroup());
        if (setVoters.size() < PEER_LOCAL_MIN_VOTES)
            return false;

        addrOld = addrPeerLocal;
        fRemoveOld = fPeerLocalOwned && addrOld.IsValid();
        addrPeerLocal = ip;
        mapPeerLocalVotes.clear();
    }

    CService addrNew(ip, GetListenPort());
    bool fOwned;
    {
        LOCK(cs_mapLocalHost);
        if (fRemoveOld)
            mapLocalHost.erase(addrOld);
        // Leave an address that UPnP, -externalip or an interface already
        // gave us alone; only one we add here is ours to remove later
        fOwned = mapLocalHost.count(ip) == 0;
    }
    AddLocal(addrNew, LOCAL_PEER);
    {
        LOCK(cs_peerLocal);
        fPeerLocalOwned = fOwned;
        fLocalAddressChanged = true;
    }
    if (fRemoveOld)
        printf("Public address changed from %s to %s (reported by peers)\n", addrOld.ToString().c_str(), addrNew.ToString().c_str());
    else
        printf("Public address %s learned from peers\n", addrNew.ToString().c_str());
    return true;
}

bool TakeLocalAddressChanged()
{
    LOCK(cs_peerLocal);
    bool fChanged = fLocalAddressChanged;
    fLocalAddressChanged = false;
    return fChanged;
}

void AddressCurrentlyConnected(const CService& addr)
{
    addrman.Connected(addr);
}







CNode* FindNode(const CNetAddr& ip)
{
    {
        LOCK(cs_vNodes);
        BOOST_FOREACH(CNode* pnode, vNodes)
            if ((CNetAddr)pnode->addr == ip)
                return (pnode);
    }
    return NULL;
}

CNode* FindNode(std::string addrName)
{
    LOCK(cs_vNodes);
    BOOST_FOREACH(CNode* pnode, vNodes)
        if (pnode->addrName == addrName)
            return (pnode);
    return NULL;
}

CNode* FindNode(const CService& addr)
{
    {
        LOCK(cs_vNodes);
        BOOST_FOREACH(CNode* pnode, vNodes)
            if ((CService)pnode->addr == addr)
                return (pnode);
    }
    return NULL;
}

CNode* ConnectNode(CAddress addrConnect, const char *pszDest)
{
    if (pszDest == NULL) {
        if (IsLocal(addrConnect))
            return NULL;

        // Look for an existing connection
        CNode* pnode = FindNode((CService)addrConnect);
        if (pnode)
        {
            pnode->AddRef();
            return pnode;
        }
    }


    /// debug print
    printf("trying connection %s lastseen=%.1fhrs\n",
        pszDest ? pszDest : addrConnect.ToString().c_str(),
        pszDest ? 0 : (double)(GetAdjustedTime() - addrConnect.nTime)/3600.0);

    // Connect
    SOCKET hSocket;
    if (pszDest ? ConnectSocketByName(addrConnect, hSocket, pszDest, GetDefaultPort()) : ConnectSocket(addrConnect, hSocket))
    {
        addrman.Attempt(addrConnect);

        /// debug print
        printf("connected %s\n", pszDest ? pszDest : addrConnect.ToString().c_str());

        // Set to non-blocking
#ifdef WIN32
        u_long nOne = 1;
        if (ioctlsocket(hSocket, FIONBIO, &nOne) == SOCKET_ERROR)
            printf("ConnectSocket() : ioctlsocket non-blocking setting failed, error %d\n", WSAGetLastError());
#else
        if (fcntl(hSocket, F_SETFL, O_NONBLOCK) == SOCKET_ERROR)
            printf("ConnectSocket() : fcntl non-blocking setting failed, error %d\n", errno);
#endif

        // Add node
        CNode* pnode = new CNode(hSocket, addrConnect, pszDest ? pszDest : "", false);
        pnode->AddRef();

        {
            LOCK(cs_vNodes);
            vNodes.push_back(pnode);
        }

        pnode->nTimeConnected = GetTime();
        return pnode;
    }
    else
    {
        return NULL;
    }
}

void CNode::CloseSocketDisconnect()
{
    fDisconnect = true;
    if (hSocket != INVALID_SOCKET)
    {
        printf("disconnecting node %s\n", addrName.c_str());
        closesocket(hSocket);
        hSocket = INVALID_SOCKET;
        vRecv.clear();
    }
}

void CNode::Cleanup()
{
}


void CNode::PushVersion()
{
    /// when NTP implemented, change to just nTime = GetAdjustedTime()
    int64_t nTime = (fInbound ? GetAdjustedTime() : GetTime());
    CAddress addrYou = (addr.IsRoutable() && !IsProxy(addr) ? addr : CAddress(CService("0.0.0.0",0)));
    CAddress addrMe = GetLocalAddress(&addr);
    RAND_bytes((unsigned char*)&nLocalHostNonce, sizeof(nLocalHostNonce));
    printf("send version message: version %d, blocks=%d, us=%s, them=%s, peer=%s\n", PROTOCOL_VERSION, nBestHeight, addrMe.ToString().c_str(), addrYou.ToString().c_str(), addr.ToString().c_str());
    PushMessage("version", PROTOCOL_VERSION, nLocalServices, nTime, addrYou, addrMe,
                nLocalHostNonce, FormatSubVersion(CLIENT_NAME, CLIENT_VERSION, std::vector<string>()), nBestHeight);
}





std::map<CNetAddr, int64_t> CNode::setBanned;
CCriticalSection CNode::cs_setBanned;
std::atomic<int> CNode::nLastNodeId(0);
std::atomic<uint64_t> CNode::nTotalBytesSent(0);
std::atomic<uint64_t> CNode::nTotalBytesRecv(0);

std::list<std::string> vAddedNodes;
CCriticalSection cs_vAddedNodes;
int64_t nStartupTime = GetTime();

void CNode::ClearBanned()
{
    LOCK(cs_setBanned);
    setBanned.clear();
}

void CNode::Ban(const CNetAddr& ip, int64_t nUntil)
{
    LOCK(cs_setBanned);
    if (setBanned[ip] < nUntil)
        setBanned[ip] = nUntil;
}

bool CNode::Unban(const CNetAddr& ip)
{
    LOCK(cs_setBanned);
    return setBanned.erase(ip) > 0;
}

void CNode::GetBanned(std::map<CNetAddr, int64_t>& banned)
{
    LOCK(cs_setBanned);
    int64_t nNow = GetTime();
    for (std::map<CNetAddr, int64_t>::iterator it = setBanned.begin(); it != setBanned.end(); )
    {
        if (it->second <= nNow)
            setBanned.erase(it++);
        else
            ++it;
    }
    banned = setBanned;
}

bool CNode::IsBanned(CNetAddr ip)
{
    bool fResult = false;
    {
        LOCK(cs_setBanned);
        std::map<CNetAddr, int64_t>::iterator i = setBanned.find(ip);
        if (i != setBanned.end())
        {
            int64_t t = (*i).second;
            if (GetTime() < t)
                fResult = true;
        }
    }
    return fResult;
}

bool CNode::Misbehaving(int howmuch)
{
    if (addr.IsLocal())
    {
        printf("Warning: Local node %s misbehaving (delta: %d)!\n", addrName.c_str(), howmuch);
        return false;
    }

    nMisbehavior += howmuch;
    if (nMisbehavior >= GetArg("-banscore", 100))
    {
        int64_t banTime = GetTime()+GetArg("-bantime", 60*60*24);  // Default 24-hour ban
        printf("Misbehaving: %s (%d -> %d) DISCONNECTING\n", addr.ToString().c_str(), nMisbehavior-howmuch, nMisbehavior);
        {
            LOCK(cs_setBanned);
            if (setBanned[addr] < banTime)
                setBanned[addr] = banTime;
        }
        CloseSocketDisconnect();
        return true;
    } else
        printf("Misbehaving: %s (%d -> %d)\n", addr.ToString().c_str(), nMisbehavior-howmuch, nMisbehavior);
    return false;
}

#undef X
#define X(name) stats.name = name
void CNode::copyStats(CNodeStats &stats)
{
    stats.nodeid = id;
    X(nServices);
    X(nLastSend);
    X(nLastRecv);
    X(nTimeConnected);
    X(addrName);
    X(nVersion);
    X(strSubVer);
    X(fInbound);
    X(nStartingHeight);
    X(nKnownHeight);
    X(nMisbehavior);
    X(nSendBytes);
    X(nRecvBytes);
    stats.dPingTime = ((double)nPingUsecTime) / 1e6;
    stats.dPingWait = nPingNonceSent ? ((double)(GetTimeMicros() - nPingUsecStart)) / 1e6 : 0;
    stats.dMinPing = ((double)nMinPingUsecTime) / 1e6;
    stats.addrLocal = addrLocal.IsValid() ? addrLocal.ToString() : "";
    stats.fSyncNode = IsSyncNode(this);
    X(fAddedNode);
}
#undef X










void ThreadSocketHandler(void* parg)
{
    // Make this thread recognisable as the networking thread
    RenameThread("1337-net");

    try
    {
        vnThreadsRunning[THREAD_SOCKETHANDLER]++;
        ThreadSocketHandler2(parg);
        vnThreadsRunning[THREAD_SOCKETHANDLER]--;
    }
    catch (std::exception& e) {
        vnThreadsRunning[THREAD_SOCKETHANDLER]--;
        PrintException(&e, "ThreadSocketHandler()");
    } catch (...) {
        vnThreadsRunning[THREAD_SOCKETHANDLER]--;
        throw; // support pthread_cancel()
    }
    printf("ThreadSocketHandler exited\n");
}

void ThreadSocketHandler2(void* parg)
{
    printf("ThreadSocketHandler started\n");
    list<CNode*> vNodesDisconnected;
    unsigned int nPrevNodeCount = 0;

    while (true)
    {
        //
        // Disconnect nodes
        //
        {
            LOCK(cs_vNodes);
            // Disconnect unused nodes
            vector<CNode*> vNodesCopy = vNodes;
            BOOST_FOREACH(CNode* pnode, vNodesCopy)
            {
                if (pnode->fDisconnect ||
                    (pnode->GetRefCount() <= 0 && pnode->vRecv.empty() && pnode->vSend.empty()))
                {
                    // remove from vNodes
                    vNodes.erase(remove(vNodes.begin(), vNodes.end(), pnode), vNodes.end());

                    // stop syncing from it; ThreadMessageHandler picks another peer
                    if (pnode == pnodeSync)
                        pnodeSync = NULL;

                    // release outbound grant (if any)
                    pnode->grantOutbound.Release();

                    // close socket and cleanup
                    pnode->CloseSocketDisconnect();
                    pnode->Cleanup();

                    // hold in disconnected pool until all refs are released
                    if (pnode->fNetworkNode || pnode->fInbound)
                        pnode->Release();
                    vNodesDisconnected.push_back(pnode);
                }
            }

            // Delete disconnected nodes
            list<CNode*> vNodesDisconnectedCopy = vNodesDisconnected;
            BOOST_FOREACH(CNode* pnode, vNodesDisconnectedCopy)
            {
                // wait until threads are done using it
                if (pnode->GetRefCount() <= 0)
                {
                    bool fDelete = false;
                    {
                        TRY_LOCK(pnode->cs_vSend, lockSend);
                        if (lockSend)
                        {
                            TRY_LOCK(pnode->cs_vRecv, lockRecv);
                            if (lockRecv)
                            {
                                TRY_LOCK(pnode->cs_mapRequests, lockReq);
                                if (lockReq)
                                {
                                    TRY_LOCK(pnode->cs_inventory, lockInv);
                                    if (lockInv)
                                        fDelete = true;
                                }
                            }
                        }
                    }
                    if (fDelete)
                    {
                        vNodesDisconnected.remove(pnode);
                        delete pnode;
                    }
                }
            }
        }
        if (vNodes.size() != nPrevNodeCount)
        {
            nPrevNodeCount = vNodes.size();
            uiInterface.NotifyNumConnectionsChanged(vNodes.size());
        }


        //
        // Find which sockets have data to receive
        //
        struct timeval timeout;
        timeout.tv_sec  = 0;
        timeout.tv_usec = 50000; // frequency to poll pnode->vSend

        fd_set fdsetRecv;
        fd_set fdsetSend;
        fd_set fdsetError;
        FD_ZERO(&fdsetRecv);
        FD_ZERO(&fdsetSend);
        FD_ZERO(&fdsetError);
        SOCKET hSocketMax = 0;
        bool have_fds = false;

        BOOST_FOREACH(SOCKET hListenSocket, vhListenSocket) {
            FD_SET(hListenSocket, &fdsetRecv);
            hSocketMax = max(hSocketMax, hListenSocket);
            have_fds = true;
        }
        {
            LOCK(cs_vNodes);
            BOOST_FOREACH(CNode* pnode, vNodes)
            {
                if (pnode->hSocket == INVALID_SOCKET)
                    continue;
                FD_SET(pnode->hSocket, &fdsetRecv);
                FD_SET(pnode->hSocket, &fdsetError);
                hSocketMax = max(hSocketMax, pnode->hSocket);
                have_fds = true;
                {
                    TRY_LOCK(pnode->cs_vSend, lockSend);
                    if (lockSend && !pnode->vSend.empty())
                        FD_SET(pnode->hSocket, &fdsetSend);
                }
            }
        }

        vnThreadsRunning[THREAD_SOCKETHANDLER]--;
        int nSelect = select(have_fds ? hSocketMax + 1 : 0,
                             &fdsetRecv, &fdsetSend, &fdsetError, &timeout);
        vnThreadsRunning[THREAD_SOCKETHANDLER]++;
        if (fShutdown)
            return;
        if (nSelect == SOCKET_ERROR)
        {
            if (have_fds)
            {
                int nErr = WSAGetLastError();
                printf("socket select error %d\n", nErr);
                for (unsigned int i = 0; i <= hSocketMax; i++)
                    FD_SET(i, &fdsetRecv);
            }
            FD_ZERO(&fdsetSend);
            FD_ZERO(&fdsetError);
            MilliSleep(timeout.tv_usec/1000);
        }


        //
        // Accept new connections
        //
        BOOST_FOREACH(SOCKET hListenSocket, vhListenSocket)
        if (hListenSocket != INVALID_SOCKET && FD_ISSET(hListenSocket, &fdsetRecv))
        {
#ifdef USE_IPV6
            struct sockaddr_storage sockaddr;
#else
            struct sockaddr sockaddr;
#endif
            socklen_t len = sizeof(sockaddr);
            SOCKET hSocket = accept(hListenSocket, (struct sockaddr*)&sockaddr, &len);
            CAddress addr;
            int nInbound = 0;
            int nInboundSameIP = 0;

            if (hSocket != INVALID_SOCKET)
                if (!addr.SetSockAddr((const struct sockaddr*)&sockaddr))
                    printf("Warning: Unknown socket family\n");

            {
                LOCK(cs_vNodes);
                BOOST_FOREACH(CNode* pnode, vNodes)
                    if (pnode->fInbound)
                    {
                        nInbound++;
                        if ((CNetAddr)pnode->addr == (CNetAddr)addr)
                            nInboundSameIP++;
                    }
            }

            if (hSocket == INVALID_SOCKET)
            {
                int nErr = WSAGetLastError();
                if (nErr != WSAEWOULDBLOCK)
                    printf("socket error accept failed: %d\n", nErr);
            }
            else if (nInbound >= GetArg("-maxconnections", 125) - MAX_OUTBOUND_CONNECTIONS)
            {
                closesocket(hSocket);
            }
            else if (CNode::IsBanned(addr))
            {
                printf("connection from %s dropped (banned)\n", addr.ToString().c_str());
                closesocket(hSocket);
            }
            else if (nInboundSameIP >= MAX_INBOUND_PER_IP && !addr.IsLocal())
            {
                // One address could otherwise take every inbound slot. Two
                // wallets behind one internet connection still both fit.
                printf("connection from %s dropped (already %d from this address)\n", addr.ToString().c_str(), nInboundSameIP);
                closesocket(hSocket);
            }
            else
            {
                printf("accepted connection %s\n", addr.ToString().c_str());
                CNode* pnode = new CNode(hSocket, addr, "", true);
                pnode->AddRef();
                {
                    LOCK(cs_vNodes);
                    vNodes.push_back(pnode);
                }
            }
        }


        //
        // Service each socket
        //
        vector<CNode*> vNodesCopy;
        {
            LOCK(cs_vNodes);
            vNodesCopy = vNodes;
            BOOST_FOREACH(CNode* pnode, vNodesCopy)
                pnode->AddRef();
        }
        BOOST_FOREACH(CNode* pnode, vNodesCopy)
        {
            if (fShutdown)
                return;

            //
            // Receive
            //
            if (pnode->hSocket == INVALID_SOCKET)
                continue;
            if (FD_ISSET(pnode->hSocket, &fdsetRecv) || FD_ISSET(pnode->hSocket, &fdsetError))
            {
                TRY_LOCK(pnode->cs_vRecv, lockRecv);
                if (lockRecv)
                {
                    CDataStream& vRecv = pnode->vRecv;
                    unsigned int nPos = vRecv.size();

                    if (nPos > ReceiveBufferSize()) {
                        if (!pnode->fDisconnect)
                            printf("socket recv flood control disconnect (%" PRIszu " bytes)\n", vRecv.size());
                        pnode->CloseSocketDisconnect();
                    }
                    else {
                        // typical socket buffer is 8K-64K
                        char pchBuf[0x10000];
                        int nBytes = recv(pnode->hSocket, pchBuf, sizeof(pchBuf), MSG_DONTWAIT);
                        if (nBytes > 0)
                        {
                            vRecv.resize(nPos + nBytes);
                            memcpy(&vRecv[nPos], pchBuf, nBytes);
                            pnode->nLastRecv = GetTime();
                            pnode->nRecvBytes += nBytes;
                            CNode::nTotalBytesRecv += nBytes;

                            // If a whole message is now waiting (its 24-byte
                            // header plus the payload size the header gives),
                            // wake the message handler instead of letting it
                            // finish its nap
                            if (vRecv.size() >= 24)
                            {
                                unsigned int nPayload = (unsigned char)vRecv[16] | ((unsigned char)vRecv[17] << 8) |
                                                        ((unsigned char)vRecv[18] << 16) | ((unsigned int)(unsigned char)vRecv[19] << 24);
                                if (vRecv.size() - 24 >= nPayload)
                                    WakeMessageHandler();
                            }
                        }
                        else if (nBytes == 0)
                        {
                            // socket closed gracefully
                            if (!pnode->fDisconnect)
                                printf("socket closed\n");
                            pnode->CloseSocketDisconnect();
                        }
                        else if (nBytes < 0)
                        {
                            // error
                            int nErr = WSAGetLastError();
                            if (nErr != WSAEWOULDBLOCK && nErr != WSAEMSGSIZE && nErr != WSAEINTR && nErr != WSAEINPROGRESS)
                            {
                                if (!pnode->fDisconnect)
                                    printf("socket recv error %d\n", nErr);
                                pnode->CloseSocketDisconnect();
                            }
                        }
                    }
                }
            }

            //
            // Send
            //
            if (pnode->hSocket == INVALID_SOCKET)
                continue;
            if (FD_ISSET(pnode->hSocket, &fdsetSend))
            {
                TRY_LOCK(pnode->cs_vSend, lockSend);
                if (lockSend)
                {
                    CDataStream& vSend = pnode->vSend;
                    if (!vSend.empty())
                    {
                        int nBytes = send(pnode->hSocket, &vSend[0], vSend.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
                        if (nBytes > 0)
                        {
                            vSend.erase(vSend.begin(), vSend.begin() + nBytes);
                            pnode->nLastSend = GetTime();
                            pnode->nSendBytes += nBytes;
                            CNode::nTotalBytesSent += nBytes;
                        }
                        else if (nBytes < 0)
                        {
                            // error
                            int nErr = WSAGetLastError();
                            if (nErr != WSAEWOULDBLOCK && nErr != WSAEMSGSIZE && nErr != WSAEINTR && nErr != WSAEINPROGRESS)
                            {
                                printf("socket send error %d\n", nErr);
                                pnode->CloseSocketDisconnect();
                            }
                        }
                    }
                }
            }

            //
            // Inactivity checking
            //
            if (pnode->vSend.empty())
                pnode->nLastSendEmpty = GetTime();
            if (GetTime() - pnode->nTimeConnected > 60)
            {
                if (pnode->nLastRecv == 0 || pnode->nLastSend == 0)
                {
                    printf("socket no message in first 60 seconds, %d %d\n", pnode->nLastRecv != 0, pnode->nLastSend != 0);
                    pnode->fDisconnect = true;
                }
                else if (GetTime() - pnode->nLastSend > 90*60 && GetTime() - pnode->nLastSendEmpty > 90*60)
                {
                    printf("socket not sending\n");
                    pnode->fDisconnect = true;
                }
                else if (GetTime() - pnode->nLastRecv > 90*60)
                {
                    printf("socket inactivity timeout\n");
                    pnode->fDisconnect = true;
                }
            }
        }
        {
            LOCK(cs_vNodes);
            BOOST_FOREACH(CNode* pnode, vNodesCopy)
                pnode->Release();
        }

        MilliSleep(10);
    }
}









#ifdef USE_UPNP
void ThreadMapPort(void* parg)
{
    // Make this thread recognisable as the UPnP thread
    RenameThread("1337-UPnP");

    try
    {
        vnThreadsRunning[THREAD_UPNP]++;
        ThreadMapPort2(parg);
        vnThreadsRunning[THREAD_UPNP]--;
    }
    catch (std::exception& e) {
        vnThreadsRunning[THREAD_UPNP]--;
        PrintException(&e, "ThreadMapPort()");
    } catch (...) {
        vnThreadsRunning[THREAD_UPNP]--;
        PrintException(NULL, "ThreadMapPort()");
    }
    printf("ThreadMapPort exited\n");
}

void ThreadMapPort2(void* parg)
{
    printf("ThreadMapPort started\n");

    std::string port = strprintf("%u", GetListenPort());
    const char * multicastif = 0;
    const char * minissdpdpath = 0;
    struct UPNPDev * devlist = 0;
    char lanaddr[64];
	
    #ifndef UPNPDISCOVER_SUCCESS
    /* miniupnpc 1.5 */
        devlist = upnpDiscover(2000, multicastif, minissdpdpath, 0);
    #elif MINIUPNPC_API_VERSION < 14
    /* miniupnpc 1.6 */
        int error = 0;
	devlist = upnpDiscover(2000, multicastif, minissdpdpath, 0, 0, &error);
    #else
    /* miniupnpc 1.9 */
        int error = 0;
	/* the 2 before &error used to be the TTL: how many router hops the search
       for the router may cross; 4 also finds routers behind an extra router */
    devlist = upnpDiscover(2000, multicastif, minissdpdpath, 0, 0, 4, &error);
    #endif

    struct UPNPUrls urls;
    struct IGDdatas data;
    int r;

#if MINIUPNPC_API_VERSION >= 18
    /* miniupnpc 2.2.8+ also reports the WAN address */
    char wanaddr[64];
    r = UPNP_GetValidIGD(devlist, &urls, &data, lanaddr, sizeof(lanaddr), wanaddr, sizeof(wanaddr));
#else
    r = UPNP_GetValidIGD(devlist, &urls, &data, lanaddr, sizeof(lanaddr));
#endif
    if (r == 1)
    {
        if (fDiscover) {
            char externalIPAddress[40];
            r = UPNP_GetExternalIPAddress(urls.controlURL, data.first.servicetype, externalIPAddress);
            if(r != UPNPCOMMAND_SUCCESS)
                printf("UPnP: GetExternalIPAddress() returned %d\n", r);
            else
            {
                if(externalIPAddress[0])
                {
                    printf("UPnP: ExternalIPAddress = %s\n", externalIPAddress);
                    AddLocal(CNetAddr(externalIPAddress), LOCAL_UPNP);
                }
                else
                    printf("UPnP: GetExternalIPAddress failed.\n");
            }
        }

        string strDesc = "1337 " + FormatFullVersion();
#ifndef UPNPDISCOVER_SUCCESS
        /* miniupnpc 1.5 */
        r = UPNP_AddPortMapping(urls.controlURL, data.first.servicetype,
                            port.c_str(), port.c_str(), lanaddr, strDesc.c_str(), "TCP", 0);
#else
        /* miniupnpc 1.6 */
        r = UPNP_AddPortMapping(urls.controlURL, data.first.servicetype,
                            port.c_str(), port.c_str(), lanaddr, strDesc.c_str(), "TCP", 0, "0");
#endif

        if(r!=UPNPCOMMAND_SUCCESS)
            printf("AddPortMapping(%s, %s, %s) failed with code %d (%s)\n",
                port.c_str(), port.c_str(), lanaddr, r, strupnperror(r));
        else
            printf("UPnP Port Mapping successful.\n");
        int i = 1;
        while (true)
        {
            if (fShutdown || !fUseUPnP)
            {
                r = UPNP_DeletePortMapping(urls.controlURL, data.first.servicetype, port.c_str(), "TCP", 0);
                printf("UPNP_DeletePortMapping() returned : %d\n", r);
                freeUPNPDevlist(devlist); devlist = 0;
                FreeUPNPUrls(&urls);
                return;
            }
            if (i % 600 == 0) // Refresh every 20 minutes
            {
#ifndef UPNPDISCOVER_SUCCESS
                /* miniupnpc 1.5 */
                r = UPNP_AddPortMapping(urls.controlURL, data.first.servicetype,
                                    port.c_str(), port.c_str(), lanaddr, strDesc.c_str(), "TCP", 0);
#else
                /* miniupnpc 1.6 */
                r = UPNP_AddPortMapping(urls.controlURL, data.first.servicetype,
                                    port.c_str(), port.c_str(), lanaddr, strDesc.c_str(), "TCP", 0, "0");
#endif

                if(r!=UPNPCOMMAND_SUCCESS)
                    printf("AddPortMapping(%s, %s, %s) failed with code %d (%s)\n",
                        port.c_str(), port.c_str(), lanaddr, r, strupnperror(r));
                else
                    printf("UPnP Port Mapping successful.\n");;
            }
            MilliSleep(2000);
            i++;
        }
    } else {
        printf("No valid UPnP IGDs found\n");
        freeUPNPDevlist(devlist); devlist = 0;
        if (r != 0)
            FreeUPNPUrls(&urls);
        while (true)
        {
            if (fShutdown || !fUseUPnP)
                return;
            MilliSleep(2000);
        }
    }
}

void MapPort()
{
    if (fUseUPnP && vnThreadsRunning[THREAD_UPNP] < 1)
    {
        if (!NewThread(ThreadMapPort, NULL))
            printf("Error: ThreadMapPort(ThreadMapPort) failed\n");
    }
}
#else
void MapPort()
{
    // Intentionally left blank.
}
#endif


// DNS seeds
// Each pair gives a source name and a seed name.
// The first name is used as information source for addrman.
// The second name should resolve to a list of seed addresses.
// com-node are maintained by the community
// lab-node are maintained by nlabs support team
static const char *strDNSSeed[][2] = {
    {"com-node", "elite01.elitecurrency.info"},
    {"com-node", "elite02.elitecurrency.info"},
    {"lab-node", "ec1.nerdlabs.dev"},
    {"lab-node", "ec2.nerdlabs.dev"},
    {"lab-node", "ec3.nerdlabs.dev"},
    {"lab-node", "ec4.nerdlabs.dev"},
    {"lab-node", "ec5.nerdlabs.dev"},
    {"lab-node", "ec6.nerdlabs.dev"},

	
};

void ThreadDNSAddressSeed(void* parg)
{
    // Make this thread recognisable as the DNS seeding thread
    RenameThread("1337-dnsseed");

    try
    {
        vnThreadsRunning[THREAD_DNSSEED]++;
        ThreadDNSAddressSeed2(parg);
        vnThreadsRunning[THREAD_DNSSEED]--;
    }
    catch (std::exception& e) {
        vnThreadsRunning[THREAD_DNSSEED]--;
        PrintException(&e, "ThreadDNSAddressSeed()");
    } catch (...) {
        vnThreadsRunning[THREAD_DNSSEED]--;
        throw; // support pthread_cancel()
    }
    printf("ThreadDNSAddressSeed exited\n");
}

// Look the DNS seed names up and add what they return to the address book.
// Returns how many addresses were found; also appends them to *pvFound.
static int QueryDNSSeeds(vector<CAddress>* pvFound = NULL)
{
    int found = 0;

    if (!fTestNet)
    {
        printf("Loading addresses from DNS seeds (could take a while)\n");

        for (unsigned int seed_idx = 0; seed_idx < ARRAYLEN(strDNSSeed); seed_idx++) {
            if (HaveNameProxy()) {
                AddOneShot(strDNSSeed[seed_idx][1]);
            } else {
                vector<CNetAddr> vaddr;
                vector<CAddress> vAdd;
                if (LookupHost(strDNSSeed[seed_idx][1], vaddr))
                {
                    BOOST_FOREACH(CNetAddr& ip, vaddr)
                    {
                        int nOneDay = 24*3600;
                        CAddress addr = CAddress(CService(ip, GetDefaultPort()));
                        addr.nTime = GetTime() - 3*nOneDay - GetRand(4*nOneDay); // use a random age between 3 and 7 days old
                        vAdd.push_back(addr);
                        found++;
                    }
                }
                addrman.Add(vAdd, CNetAddr(strDNSSeed[seed_idx][0], true));
                if (pvFound)
                    pvFound->insert(pvFound->end(), vAdd.begin(), vAdd.end());
            }
        }
    }
    return found;
}

void ThreadDNSAddressSeed2(void* parg)
{
    printf("ThreadDNSAddressSeed started\n");
    int found = QueryDNSSeeds();
    printf("%d addresses found from DNS seeds\n", found);
}












unsigned int pnSeed[] =
{
	0xd6a5372d,
	0x4c88e2bc,
	0xed52c780,
	0xb4858368,
};

void DumpAddresses()
{
    int64_t nStart = GetTimeMillis();

    CAddrDB adb;
    adb.Write(addrman);

    printf("Flushed %d addresses to peers.dat  %" PRId64 "ms\n",
           addrman.size(), GetTimeMillis() - nStart);
}

void ThreadDumpAddress2(void* parg)
{
    vnThreadsRunning[THREAD_DUMPADDRESS]++;
    while (!fShutdown)
    {
        DumpAddresses();
        vnThreadsRunning[THREAD_DUMPADDRESS]--;
        MilliSleep(600000);
        vnThreadsRunning[THREAD_DUMPADDRESS]++;
    }
    vnThreadsRunning[THREAD_DUMPADDRESS]--;
}

void ThreadDumpAddress(void* parg)
{
    // Make this thread recognisable as the address dumping thread
    RenameThread("1337-adrdump");

    try
    {
        ThreadDumpAddress2(parg);
    }
    catch (std::exception& e) {
        PrintException(&e, "ThreadDumpAddress()");
    }
    printf("ThreadDumpAddress exited\n");
}

void ThreadOpenConnections(void* parg)
{
    // Make this thread recognisable as the connection opening thread
    RenameThread("1337-opencon");

    try
    {
        vnThreadsRunning[THREAD_OPENCONNECTIONS]++;
        ThreadOpenConnections2(parg);
        vnThreadsRunning[THREAD_OPENCONNECTIONS]--;
    }
    catch (std::exception& e) {
        vnThreadsRunning[THREAD_OPENCONNECTIONS]--;
        PrintException(&e, "ThreadOpenConnections()");
    } catch (...) {
        vnThreadsRunning[THREAD_OPENCONNECTIONS]--;
        PrintException(NULL, "ThreadOpenConnections()");
    }
    printf("ThreadOpenConnections exited\n");
}

void static ProcessOneShot()
{
    string strDest;
    {
        LOCK(cs_vOneShots);
        if (vOneShots.empty())
            return;
        strDest = vOneShots.front();
        vOneShots.pop_front();
    }
    CAddress addr;
    CSemaphoreGrant grant(*semOutbound, true);
    if (grant) {
        if (!OpenNetworkConnection(addr, &grant, strDest.c_str(), true))
            AddOneShot(strDest);
    }
}

void static ThreadStakeMiner(void* parg)
{
    printf("ThreadStakeMiner started\n");
    CWallet* pwallet = (CWallet*)parg;
    try
    {
        vnThreadsRunning[THREAD_STAKE_MINER]++;
        StakeMiner(pwallet);
        vnThreadsRunning[THREAD_STAKE_MINER]--;
    }
    catch (std::exception& e) {
        vnThreadsRunning[THREAD_STAKE_MINER]--;
        PrintException(&e, "ThreadStakeMiner()");
    } catch (...) {
        vnThreadsRunning[THREAD_STAKE_MINER]--;
        PrintException(NULL, "ThreadStakeMiner()");
    }
    printf("ThreadStakeMiner exiting, %d threads remaining\n", vnThreadsRunning[THREAD_STAKE_MINER]);
}

// Outgoing connection attempts that failed, by address: failures in a row and
// when we last tried. An address that keeps failing is tried less and less
// often (1, 2, 4 ... minutes, at most an hour apart). Without this, a wallet
// that knows only a few addresses tried the same dead ones every few
// seconds. Only used by ThreadOpenConnections2.
static std::map<CService, std::pair<int, int64_t> > mapConnectFailures;

// How long to leave an address that has failed nFailures times in a row
static int64_t ConnectRetryDelay(int nFailures)
{
    if (nFailures <= 0)
        return 0;
    return std::min((int64_t)60 << std::min(nFailures - 1, 6), (int64_t)60 * 60);
}

void ThreadOpenConnections2(void* parg)
{
    printf("ThreadOpenConnections started\n");

    // Connect to specific addresses
    if (mapArgs.count("-connect") && mapMultiArgs["-connect"].size() > 0)
    {
        for (int64_t nLoop = 0;; nLoop++)
        {
            ProcessOneShot();
            BOOST_FOREACH(string strAddr, mapMultiArgs["-connect"])
            {
                CAddress addr;
                OpenNetworkConnection(addr, NULL, strAddr.c_str());
                for (int i = 0; i < 10 && i < nLoop; i++)
                {
                    MilliSleep(500);
                    if (fShutdown)
                        return;
                }
            }
            MilliSleep(500);
        }
    }

    // Initiate network connections
    int64_t nStart = GetTime();
    while (true)
    {
        ProcessOneShot();

        vnThreadsRunning[THREAD_OPENCONNECTIONS]--;
        MilliSleep(500);
        vnThreadsRunning[THREAD_OPENCONNECTIONS]++;
        if (fShutdown)
            return;


        vnThreadsRunning[THREAD_OPENCONNECTIONS]--;
        CSemaphoreGrant grant(*semOutbound);
        vnThreadsRunning[THREAD_OPENCONNECTIONS]++;
        if (fShutdown)
            return;

        // Add seed nodes if IRC isn't working
        if (addrman.size()==0 && (GetTime() - nStart > 60) && !fTestNet)
        {
            std::vector<CAddress> vAdd;
            for (unsigned int i = 0; i < ARRAYLEN(pnSeed); i++)
            {
                // It'll only connect to one or two seed nodes because once it connects,
                // it'll get a pile of addresses with newer timestamps.
                // Seed nodes are given a random 'last seen time' of between one and two
                // weeks ago.
                const int64_t nOneWeek = 7*24*60*60;
                struct in_addr ip;
                memcpy(&ip, &pnSeed[i], sizeof(ip));
                CAddress addr(CService(ip, GetDefaultPort()));
                addr.nTime = GetTime()-GetRand(nOneWeek)-nOneWeek;
                vAdd.push_back(addr);
            }
            addrman.Add(vAdd, CNetAddr("127.0.0.1"));
        }

        //
        // Choose an address to connect to based on most recently seen
        //
        CAddress addrConnect;

        // Only connect out to one peer per network group (/16 for IPv4).
        // Do this here so we don't have to critsect vNodes inside mapAddresses critsect.
        int nOutbound = 0;
        set<vector<unsigned char> > setConnected;
        {
            LOCK(cs_vNodes);
            BOOST_FOREACH(CNode* pnode, vNodes) {
                if (!pnode->fInbound) {
                    setConnected.insert(pnode->addr.GetGroup());
                    nOutbound++;
                }
            }
        }

        int64_t nANow = GetAdjustedTime();

        int nTries = 0;
        while (true)
        {
            // use an nUnkBias between 10 (no outgoing connections) and 90 (8 outgoing connections)
            CAddress addr = addrman.Select(10 + min(nOutbound,8)*10);

            // if we selected an invalid address, restart
            if (!addr.IsValid() || setConnected.count(addr.GetGroup()) || IsLocal(addr))
                break;

            // If we didn't find an appropriate destination after trying 100 addresses fetched from addrman,
            // stop this loop, and let the outer loop run again (which sleeps, adds seed nodes, recalculates
            // already-connected network ranges, ...) before trying new addrman addresses.
            nTries++;
            if (nTries > 100)
                break;

            if (IsLimited(addr))
                continue;

            // only consider very recently tried nodes after 30 failed attempts
            if (nANow - addr.nLastTry < 600 && nTries < 30)
                continue;

            // leave addresses that keep failing alone for a while, however
            // few other addresses we know
            std::map<CService, std::pair<int, int64_t> >::const_iterator itFail = mapConnectFailures.find(addr);
            if (itFail != mapConnectFailures.end() &&
                GetTime() - itFail->second.second < ConnectRetryDelay(itFail->second.first))
                continue;

            // do not allow non-default ports, unless after 50 invalid addresses selected already
            if (addr.GetPort() != GetDefaultPort() && nTries < 50)
                continue;

            addrConnect = addr;
            break;
        }

        if (addrConnect.IsValid())
        {
            int64_t nNow = GetTime();
            if (OpenNetworkConnection(addrConnect, &grant))
                mapConnectFailures.erase(addrConnect);
            else
            {
                std::pair<int, int64_t>& fail = mapConnectFailures[addrConnect];
                fail.first++;
                fail.second = nNow;
                if (fail.first >= 2)
                    printf("connect to %s failed %d times in a row, next try in %d min\n",
                           addrConnect.ToString().c_str(), fail.first, (int)(ConnectRetryDelay(fail.first) / 60));
            }

            // Forget failures from long ago, so the map can't grow forever
            if (mapConnectFailures.size() > 1000)
                for (std::map<CService, std::pair<int, int64_t> >::iterator it = mapConnectFailures.begin(); it != mapConnectFailures.end(); )
                {
                    if (nNow - it->second.second > 2 * 60 * 60)
                        mapConnectFailures.erase(it++);
                    else
                        ++it;
                }
        }
    }
}

void ThreadOpenAddedConnections(void* parg)
{
    // Make this thread recognisable as the connection opening thread
    RenameThread("1337-opencon");

    try
    {
        vnThreadsRunning[THREAD_ADDEDCONNECTIONS]++;
        ThreadOpenAddedConnections2(parg);
        vnThreadsRunning[THREAD_ADDEDCONNECTIONS]--;
    }
    catch (std::exception& e) {
        vnThreadsRunning[THREAD_ADDEDCONNECTIONS]--;
        PrintException(&e, "ThreadOpenAddedConnections()");
    } catch (...) {
        vnThreadsRunning[THREAD_ADDEDCONNECTIONS]--;
        PrintException(NULL, "ThreadOpenAddedConnections()");
    }
    printf("ThreadOpenAddedConnections exited\n");
}

static std::atomic<bool> fWakeAddedConnections(false);

void WakeAddedConnections()
{
    fWakeAddedConnections = true;
}

void GetLocalAddresses(std::vector<std::pair<CService, int> >& vAddr)
{
    vAddr.clear();
    LOCK(cs_mapLocalHost);
    for (map<CNetAddr, LocalServiceInfo>::const_iterator it = mapLocalHost.begin(); it != mapLocalHost.end(); ++it)
        vAddr.push_back(std::make_pair(CService(it->first, it->second.nPort), it->second.nScore));
}

int DisconnectNodes(const std::string& strAddr, int nNodeId)
{
    int nFound = 0;
    LOCK(cs_vNodes);
    BOOST_FOREACH(CNode* pnode, vNodes)
    {
        bool fMatch = (nNodeId >= 0) ? (pnode->id == nNodeId)
                                     : (pnode->addrName == strAddr || pnode->addr.ToStringIPPort() == strAddr);
        if (fMatch)
        {
            pnode->fDisconnect = true;
            nFound++;
        }
    }
    return nFound;
}

// Keeps a connection open to each node in vAddedNodes (from -addnode and the
// addnode RPC). Compared with the old version: it keeps running when no
// -addnode was given (so nodes can be added later), resolves names again on
// every round (a seed whose IP changes is followed), doesn't wait for a free
// outbound slot (added nodes used to never connect once the 8 outbound slots
// were taken), and fixes undefined behaviour when skipping connected nodes.
void ThreadOpenAddedConnections2(void* parg)
{
    printf("ThreadOpenAddedConnections started\n");

    {
        LOCK(cs_vAddedNodes);
        BOOST_FOREACH(const string& strAddNode, mapMultiArgs["-addnode"])
            if (std::find(vAddedNodes.begin(), vAddedNodes.end(), strAddNode) == vAddedNodes.end())
                vAddedNodes.push_back(strAddNode);
    }

    while (!fShutdown)
    {
        list<string> lAddresses;
        {
            LOCK(cs_vAddedNodes);
            lAddresses = vAddedNodes;
        }

        if (HaveNameProxy())
        {
            // Names can't be resolved here; connect by name through the proxy
            BOOST_FOREACH(const string& strAddNode, lAddresses)
            {
                if (fShutdown)
                    return;
                if (FindNode(strAddNode))
                    continue;
                CAddress addr;
                if (OpenNetworkConnection(addr, NULL, strAddNode.c_str()))
                {
                    LOCK(cs_vNodes);
                    CNode* pnode = FindNode(strAddNode);
                    if (pnode)
                        pnode->fAddedNode = true;
                }
                MilliSleep(500);
            }
        }
        else
        {
            // Resolve every entry (an entry can resolve to several addresses)
            list<vector<CService> > lservAddressesToAdd;
            BOOST_FOREACH(const string& strAddNode, lAddresses)
            {
                vector<CService> vservNode(0);
                if (Lookup(strAddNode.c_str(), vservNode, GetDefaultPort(), fNameLookup, 0) && !vservNode.empty())
                {
                    lservAddressesToAdd.push_back(vservNode);
                    LOCK(cs_setservAddNodeAddresses);
                    BOOST_FOREACH(const CService& serv, vservNode)
                        setservAddNodeAddresses.insert(serv);
                }
            }

            // Drop the entries we're already connected to (on any of their addresses)
            {
                LOCK(cs_vNodes);
                for (list<vector<CService> >::iterator it = lservAddressesToAdd.begin(); it != lservAddressesToAdd.end(); )
                {
                    bool fConnected = false;
                    BOOST_FOREACH(CNode* pnode, vNodes)
                    {
                        BOOST_FOREACH(const CService& addrNode, *it)
                            if (pnode->addr == addrNode)
                            {
                                fConnected = true;
                                pnode->fAddedNode = true;
                                break;
                            }
                        if (fConnected)
                            break;
                    }
                    if (fConnected)
                        it = lservAddressesToAdd.erase(it);
                    else
                        ++it;
                }
            }

            BOOST_FOREACH(const vector<CService>& vserv, lservAddressesToAdd)
            {
                if (fShutdown)
                    return;
                // No outbound slot needed: these are connections the user asked for
                if (OpenNetworkConnection(CAddress(vserv[0]), NULL))
                {
                    LOCK(cs_vNodes);
                    CNode* pnode = FindNode((CService)vserv[0]);
                    if (pnode)
                        pnode->fAddedNode = true;
                }
                MilliSleep(500);
            }
        }

        // Try again in 2 minutes, or as soon as addnode adds a node
        vnThreadsRunning[THREAD_ADDEDCONNECTIONS]--;
        for (int i = 0; i < 120 && !fShutdown && !fWakeAddedConnections; i++)
            MilliSleep(1000);
        fWakeAddedConnections = false;
        vnThreadsRunning[THREAD_ADDEDCONNECTIONS]++;
    }
}

// "Find more peers" (two buttons on the Peers tab, and the findpeers RPC).
// Instead of the normal pace of one address every few seconds, try a list of
// addresses many at a time, ignoring the usual "tried in the last 10 minutes"
// wait:
//   FIND_PEERS_SEEDS: the DNS seeds (looked up again) and the built-in seed nodes
//   FIND_PEERS_ALL:   every address in the address book (peers.dat), ones we
//                     have connected to before first
// Uses the same outbound slots and rules as normal connections (one peer per
// network group, bans), and stops when the slots are full, the list runs out
// or the time limit passes. StopNode waits for any worker still connecting.
static CCriticalSection cs_findPeers;
static bool fFindingPeers = false;
static int nFindPeersWorkers = 0;
static int64_t nFindPeersStarted = 0, nFindPeersMaxSeconds = 0;
static vector<CAddress> vFindPeersQueue;
static int nFindPeersTried = 0, nFindPeersConnected = 0;
static const int FIND_PEERS_WORKERS = 16;

static bool FindPeersNext(CAddress& addrRet)
{
    LOCK(cs_findPeers);
    if (fShutdown || vFindPeersQueue.empty() || GetTime() - nFindPeersStarted > nFindPeersMaxSeconds)
        return false;
    addrRet = vFindPeersQueue.back();
    vFindPeersQueue.pop_back();
    nFindPeersTried++;
    return true;
}

static void FindPeersWorkerDone()
{
    LOCK(cs_findPeers);
    if (--nFindPeersWorkers == 0)
    {
        printf("Find more peers: tried %d addresses, connected to %d\n", nFindPeersTried, nFindPeersConnected);
        vFindPeersQueue.clear();
        fFindingPeers = false;
    }
}

static void ThreadFindPeersWorker()
{
    RenameThread("1337-findpeers");
    try
    {
        CAddress addr;
        while (!fShutdown && semOutbound && FindPeersNext(addr))
        {
            // skip groups we already have a peer in (checked here, as another
            // worker may have just connected to one)
            bool fHaveGroup = false;
            {
                LOCK(cs_vNodes);
                BOOST_FOREACH(CNode* pnode, vNodes)
                    if (!pnode->fInbound && pnode->addr.GetGroup() == addr.GetGroup())
                        fHaveGroup = true;
            }
            if (fHaveGroup)
                continue;
            CSemaphoreGrant grant(*semOutbound, true);
            if (!grant)
                break; // outbound slots are full: nothing more to do
            if (OpenNetworkConnection(addr, &grant))
            {
                LOCK(cs_findPeers);
                nFindPeersConnected++;
            }
        }
    }
    catch (std::exception& e) {
        PrintException(&e, "ThreadFindPeersWorker()");
    }
    FindPeersWorkerDone();
}

static void ThreadFindPeers(int nMode)
{
    RenameThread("1337-findpeers");
    vector<CAddress> vList;
    if (nMode == FIND_PEERS_SEEDS)
    {
        printf("Find more peers: trying the seed nodes\n");
        QueryDNSSeeds(&vList);
        vector<CAddress> vFixed;
        for (unsigned int i = 0; i < ARRAYLEN(pnSeed); i++)
        {
            struct in_addr ip;
            memcpy(&ip, &pnSeed[i], sizeof(ip));
            CAddress addr(CService(ip, GetDefaultPort()));
            addr.nTime = GetTime() - GetRand(7*24*60*60) - 7*24*60*60;
            vFixed.push_back(addr);
        }
        vList.insert(vList.end(), vFixed.begin(), vFixed.end());
        addrman.Add(vFixed, CNetAddr("127.0.0.1"));
    }
    else
    {
        printf("Find more peers: trying every known address\n");
        vList = addrman.GetAll();
    }

    // drop duplicates and ones we can't use, keeping the order
    set<CService> setSeen;
    vector<CAddress> vQueue;
    BOOST_FOREACH(const CAddress& addr, vList)
    {
        if (!addr.IsValid() || !addr.IsRoutable() || IsLocal(addr) || IsLimited(addr) || !setSeen.insert(addr).second)
            continue;
        vQueue.push_back(addr);
    }
    reverse(vQueue.begin(), vQueue.end()); // workers take from the back

    LOCK(cs_findPeers);
    vFindPeersQueue.swap(vQueue);
    printf("Find more peers: %u addresses to try\n", (unsigned)vFindPeersQueue.size());
    nFindPeersWorkers = 0;
    for (int i = 0; i < FIND_PEERS_WORKERS && !fShutdown; i++)
    {
        try {
            boost::thread(&ThreadFindPeersWorker).detach();
            nFindPeersWorkers++;
        } catch (...) {
            break; // couldn't start another thread: go with the ones we have
        }
    }
    if (nFindPeersWorkers == 0)
    {
        vFindPeersQueue.clear();
        fFindingPeers = false;
    }
}

bool FindMorePeersNow(int nMode)
{
    // not before networking has started, and not with -connect (only those peers)
    if (fShutdown || semOutbound == NULL || (mapArgs.count("-connect") && mapMultiArgs["-connect"].size() > 0))
        return false;
    {
        LOCK(cs_findPeers);
        if (fFindingPeers)
            return false;
        fFindingPeers = true;
        nFindPeersStarted = GetTime();
        nFindPeersMaxSeconds = (nMode == FIND_PEERS_SEEDS) ? 60 : 300;
        nFindPeersTried = nFindPeersConnected = 0;
        nFindPeersWorkers = 0;
    }
    try {
        boost::thread(&ThreadFindPeers, nMode).detach();
    } catch (...) {
        LOCK(cs_findPeers);
        fFindingPeers = false;
        return false;
    }
    return true;
}

bool IsFindingPeers()
{
    LOCK(cs_findPeers);
    return fFindingPeers;
}

// Wait (up to ~7 s, longer than one connect attempt) for "Find more peers"
// workers to finish, so none is still connecting while the node shuts down
static void WaitForFindPeers()
{
    {
        LOCK(cs_findPeers);
        vFindPeersQueue.clear();
    }
    for (int i = 0; i < 70 && IsFindingPeers(); i++)
        MilliSleep(100);
}

// if successful, this moves the passed grant to the constructed node
bool OpenNetworkConnection(const CAddress& addrConnect, CSemaphoreGrant *grantOutbound, const char *strDest, bool fOneShot)
{
    //
    // Initiate outbound network connection
    //
    if (fShutdown)
        return false;
    if (!strDest)
        if (IsLocal(addrConnect) ||
            FindNode((CNetAddr)addrConnect) || CNode::IsBanned(addrConnect) ||
            FindNode(addrConnect.ToStringIPPort().c_str()))
            return false;
    if (strDest && FindNode(strDest))
        return false;

    vnThreadsRunning[THREAD_OPENCONNECTIONS]--;
    CNode* pnode = ConnectNode(addrConnect, strDest);
    vnThreadsRunning[THREAD_OPENCONNECTIONS]++;
    if (fShutdown)
        return false;
    if (!pnode)
        return false;
    if (grantOutbound)
        grantOutbound->MoveTo(pnode->grantOutbound);
    pnode->fNetworkNode = true;
    if (fOneShot)
        pnode->fOneShot = true;

    return true;
}








void ThreadMessageHandler(void* parg)
{
    // Make this thread recognisable as the message handling thread
    RenameThread("1337-msghand");

    try
    {
        vnThreadsRunning[THREAD_MESSAGEHANDLER]++;
        ThreadMessageHandler2(parg);
        vnThreadsRunning[THREAD_MESSAGEHANDLER]--;
    }
    catch (std::exception& e) {
        vnThreadsRunning[THREAD_MESSAGEHANDLER]--;
        PrintException(&e, "ThreadMessageHandler()");
    } catch (...) {
        vnThreadsRunning[THREAD_MESSAGEHANDLER]--;
        PrintException(NULL, "ThreadMessageHandler()");
    }
    printf("ThreadMessageHandler exited\n");
}

// Client version a peer announced in its sub-version, e.g. "/ Elite:3.0.1/"
// gives 30001 (major*10000 + minor*100 + revision); 0 if it can't be read
int PeerClientVersion(const CNode* pnode)
{
    const std::string& s = pnode->strSubVer;
    size_t pos = s.rfind(':');
    if (pos == std::string::npos)
        return 0;
    int nMajor = 0, nMinor = 0, nRevision = 0;
    if (sscanf(s.c_str() + pos + 1, "%d.%d.%d", &nMajor, &nMinor, &nRevision) < 2)
        return 0;
    return nMajor * 10000 + nMinor * 100 + nRevision;
}

// Is this peer new enough that we prefer to download from it? 3.0.1 and newer
// announce 500 blocks per getblocks request instead of 50. A threshold, not
// "highest wins", so a peer claiming a made-up higher version gains nothing.
static bool IsPreferredSyncVersion(const CNode* pnode)
{
    return PeerClientVersion(pnode) >= MIN_SYNC_PEER_VERSION;
}

// A peer's network distance in microseconds: the best (lowest) ping we've
// measured to it. Not the latest ping: a pong waits behind every block queued
// ahead of it, so while we're busy checking a batch of blocks the latest ping
// to the peer we download from can read a minute or more, however close it is.
// Not measured yet: UNKNOWN_PING_USEC, so a peer we know is close beats one we
// know nothing about.
static const int64_t UNKNOWN_PING_USEC = 2 * 1000000;
static int64_t PeerPingUsec(const CNode* pnode)
{
    if (pnode->nMinPingUsecTime > 0)
        return pnode->nMinPingUsecTime;
    if (pnode->nPingUsecTime > 0)
        return pnode->nPingUsecTime;
    return UNKNOWN_PING_USEC;
}

// Among peers of the same version tier, the lowest best ping wins; equal pings
// (rare), the one we heard from most recently
static bool BetterSyncPeer(const CNode* a, const CNode* b)
{
    int64_t pa = PeerPingUsec(a), pb = PeerPingUsec(b);
    if (pa != pb)
        return pa < pb;
    return a->nLastRecv > b->nLastRecv;
}

std::atomic<bool> fCatchingUp(false);

// The highest height a peer could honestly have right now. A peer's height
// starts as the number it sends when it connects and nothing proves it, so a
// peer could claim any height. Blocks can't be made much faster than the target
// spacing, so a claim is capped at our tip plus the blocks that could have been
// made since our tip's time (at a quarter of the 60 second target spacing),
// plus a little slack. Once we're synced (tip a few minutes old) the cap sits
// just above our own height, so made-up heights can't make us think we're
// behind.
static const int64_t PLAUSIBLE_BLOCK_SECONDS = 15;
static const int PLAUSIBLE_HEIGHT_SLACK = 100;

static int MaxPlausibleHeight()
{
    int nHeight = nBestHeightUI;          // atomics: safe from any thread
    int64_t nTipTime = nBestTimeUI;
    if (nHeight < 0)
        return std::numeric_limits<int>::max();
    int64_t nElapsed = std::max((int64_t)0, GetAdjustedTime() - nTipTime);
    int64_t nMax = (int64_t)nHeight + nElapsed / PLAUSIBLE_BLOCK_SECONDS + PLAUSIBLE_HEIGHT_SLACK;
    return (int)std::min(nMax, (int64_t)std::numeric_limits<int>::max());
}

// A peer's height as far as we believe it
static int PeerHeight(const CNode* pnode)
{
    return std::min(pnode->nKnownHeight, MaxPlausibleHeight());
}

// Which network a peer counts as when peers vote on the chain height: its /16
// group, or for local and private addresses (which all share one group) the
// address itself, so wallets on your own network count separately.
static std::vector<unsigned char> SyncGroup(const CNode* pnode)
{
    if (pnode->addr.IsRoutable())
        return pnode->addr.GetGroup();
    std::string strIP = pnode->addr.ToStringIP();
    return std::vector<unsigned char>(strIP.begin(), strIP.end());
}

// The chain height our peers agree on: the tallest height that usable peers
// in at least two different networks report, within SYNC_HEIGHT_SLACK of each
// other. Each network counts once, at its tallest peer: a lone peer far above
// everyone else is usually on its own fork, and several connections from one
// network are probably one operator, so neither counts on its own. With one
// network, its height. Heights are capped at what's plausible (PeerHeight).
// fAllowLone: once we have everything the agreeing peers have, count a lone
// taller peer after all (for choosing who to download from; not for deciding
// whether we are behind). fAllPeers: also count peers we are avoiding as sync
// peer for now (fUseAvoided is ignored). Called with cs_vNodes held.
static int AgreedPeerHeight(const vector<CNode*>& vNodesIn, bool fUseAvoided, int64_t nNow, bool fAllowLone = true, bool fAllPeers = false)
{
    // Tallest peer of each network
    std::map<std::vector<unsigned char>, int> mapGroupHeight;
    BOOST_FOREACH(CNode* pnode, vNodesIn)
    {
        if (pnode->fDisconnect || !CanSyncFrom(pnode) || (!fAllPeers && (pnode->nSyncAvoidUntil > nNow) != fUseAvoided))
            continue;
        int& nGroupHeight = mapGroupHeight.insert(std::make_pair(SyncGroup(pnode), -1)).first->second;
        nGroupHeight = std::max(nGroupHeight, PeerHeight(pnode));
    }
    if (mapGroupHeight.empty())
        return -1;
    std::vector<int> vHeights;
    for (std::map<std::vector<unsigned char>, int>::const_iterator it = mapGroupHeight.begin(); it != mapGroupHeight.end(); ++it)
        vHeights.push_back(it->second);
    std::sort(vHeights.begin(), vHeights.end(), std::greater<int>());
    if (vHeights.size() == 1)
        return vHeights[0];
    int nAgreed = vHeights[1];   // no two networks agree: don't trust the tallest alone
    for (size_t i = 0; i + 1 < vHeights.size(); i++)
        if ((int64_t)vHeights[i] - vHeights[i + 1] <= SYNC_HEIGHT_SLACK)
        {
            nAgreed = vHeights[i];
            break;
        }
    // Once we have everything the agreeing peers have, a taller peer is the
    // only way forward, so it counts after all. (If it is on a fork from
    // before our last checkpoint, its blocks are rejected and it is banned.)
    // Without this, a node whose other peers are all behind would never get
    // past them.
    if (fAllowLone && nAgreed <= nBestHeight)
        return vHeights[0];
    return nAgreed;
}

// Is this peer's height believable next to the others (not a lone outlier)?
static bool HeightAgreed(const CNode* pnode, int nAgreed)
{
    return (int64_t)PeerHeight(pnode) <= (int64_t)nAgreed + SYNC_HEIGHT_SLACK;
}

int GetAgreedPeerHeight()
{
    LOCK(cs_vNodes);
    return AgreedPeerHeight(vNodes, false, GetTime());
}

bool IsSyncNode(const CNode* pnode)
{
    return pnode == pnodeSync;
}

void ReleaseSyncNode(CNode* pnode, int64_t nSeconds)
{
    pnode->nSyncAvoidUntil = GetTime() + nSeconds;
    pnode->nSyncReleases++;
    pnode->ResetBlockPrefetch();
    LOCK(cs_vNodes);
    if (pnode == pnodeSync)
        pnodeSync = NULL;   // ThreadMessageHandler picks a new one
}

int GetBestPeerHeight()
{
    int nBest = -1;
    LOCK(cs_vNodes);
    BOOST_FOREACH(CNode* pnode, vNodes)
        if (pnode->fSuccessfullyConnected && !pnode->fDisconnect)
            nBest = std::max(nBest, pnode->nKnownHeight);
    return nBest;
}

// Pick the peer to download the block chain from. Called with cs_vNodes held.
//
// Height comes first: only peers within SYNC_HEIGHT_SLACK blocks of the height
// peers agree on are candidates, so a new node neither latches onto another
// node that is itself still syncing nor follows a lone peer on a much taller
// fork.
// Then version: a 3.0+ peer (MIN_SYNC_PEER_VERSION) is always used if there is
// one, even one we gave up on a little while ago (unless it has failed us
// MAX_PREFERRED_RETRIES times); an older wallet only when no 3.0+ peer can
// serve us. Within a tier, the lowest best ping wins.
static const int MAX_PREFERRED_RETRIES = 3;
static int64_t nSyncNodeSince = 0;   // when the current sync peer was picked
static void StartSync(const vector<CNode*>& vNodesIn)
{
    // Passes, best first: 3.0+ peers, then 3.0+ peers we recently gave up on,
    // then older peers, then any peer we gave up on.
    int64_t nNow = GetTime();
    for (int nPass = 0; nPass < 4; nPass++)
    {
        bool fPreferredOnly = (nPass < 2);
        bool fUseAvoided = (nPass % 2 == 1);

        int nMaxHeight = AgreedPeerHeight(vNodesIn, fUseAvoided, nNow);
        if (nMaxHeight < 0 && fUseAvoided)
            nMaxHeight = AgreedPeerHeight(vNodesIn, false, nNow);
        if (nMaxHeight < 0)
            continue;

        CNode* pnodeNewSync = NULL;
        BOOST_FOREACH(CNode* pnode, vNodesIn)
        {
            if (pnode->fDisconnect || !CanSyncFrom(pnode) || (pnode->nSyncAvoidUntil > nNow) != fUseAvoided)
                continue;
            if (fPreferredOnly && (!IsPreferredSyncVersion(pnode) ||
                                   (fUseAvoided && pnode->nSyncReleases >= MAX_PREFERRED_RETRIES)))
                continue;
            if (nPass == 2 && IsPreferredSyncVersion(pnode))
                continue;
            if (PeerHeight(pnode) < nMaxHeight - SYNC_HEIGHT_SLACK || !HeightAgreed(pnode, nMaxHeight))
                continue;
            if (pnodeNewSync == NULL || BetterSyncPeer(pnode, pnodeNewSync))
                pnodeNewSync = pnode;
        }
        if (pnodeNewSync)
        {
            printf("sync: downloading blocks from %s (%s, height %d, ping %d ms; peers agree on %d, us %d)\n",
                   pnodeNewSync->addrName.c_str(), pnodeNewSync->strSubVer.c_str(),
                   pnodeNewSync->nKnownHeight, (int)(PeerPingUsec(pnodeNewSync) / 1000), nMaxHeight, nBestHeight);
            pnodeNewSync->fStartSync = true;
            pnodeSync = pnodeNewSync;
            nSyncNodeSince = nNow;
            return;
        }
    }
}

// The sync peer has sent every block it is known to have. If another peer is
// clearly further ahead, move to it now rather than waiting for the stall
// watchdog, which takes two or three minutes to give up. Called with
// cs_vNodes held.
static void SwitchIfSyncNodeExhausted(const vector<CNode*>& vNodesIn)
{
    if (pnodeSync == NULL || PeerHeight(pnodeSync) > nBestHeight)
        return;
    int64_t nNow = GetTime();
    int nAgreed = AgreedPeerHeight(vNodesIn, false, nNow);
    BOOST_FOREACH(CNode* pnode, vNodesIn)
    {
        if (pnode == pnodeSync || pnode->fDisconnect || !CanSyncFrom(pnode) || pnode->nSyncAvoidUntil > nNow ||
            !HeightAgreed(pnode, nAgreed))
            continue;
        if (PeerHeight(pnode) >= nBestHeight + SYNC_SWITCH_MARGIN)
        {
            printf("sync: %s has no more blocks for us (height %d), %s is at %d, switching\n",
                   pnodeSync->addrName.c_str(), nBestHeight, pnode->addrName.c_str(), pnode->nKnownHeight);
            pnodeSync->nSyncAvoidUntil = nNow + 10 * 60;
            pnodeSync->nSyncReleases++;
            pnodeSync = NULL;
            StartSync(vNodesIn);
            return;
        }
    }
}

// The sync peer is older than MIN_SYNC_PEER_VERSION but a 3.0+ peer at the
// agreed height is connected (even one we gave up on earlier, unless it has
// failed us MAX_PREFERRED_RETRIES times): switch to it.
// Only ever from old to new, so it can't flip back and forth. Called with
// cs_vNodes held.
static void UpgradeSyncNodeIfOld(const vector<CNode*>& vNodesIn)
{
    if (pnodeSync == NULL || IsPreferredSyncVersion(pnodeSync))
        return;
    int64_t nNow = GetTime();
    int nAgreed = AgreedPeerHeight(vNodesIn, false, nNow);
    BOOST_FOREACH(CNode* pnode, vNodesIn)
    {
        if (pnode == pnodeSync || pnode->fDisconnect || !CanSyncFrom(pnode) ||
            !IsPreferredSyncVersion(pnode) || !HeightAgreed(pnode, nAgreed) || PeerHeight(pnode) <= nBestHeight ||
            (pnode->nSyncAvoidUntil > nNow && pnode->nSyncReleases >= MAX_PREFERRED_RETRIES))
            continue;
        printf("sync: %s (%s) is an older wallet, switching to %s (%s)\n",
               pnodeSync->addrName.c_str(), pnodeSync->strSubVer.c_str(),
               pnode->addrName.c_str(), pnode->strSubVer.c_str());
        pnode->nSyncAvoidUntil = 0;
        pnodeSync->nSyncAvoidUntil = nNow + 10 * 60;
        pnodeSync->nSyncReleases++;
        pnodeSync = NULL;
        StartSync(vNodesIn);
        return;
    }
}

// Another peer of the same or a newer version tier is much closer than the
// sync peer (best pings: at most half, and at least PING_SWITCH_MARGIN_USEC
// less): move to it. Only after the sync peer has had SYNC_PING_SETTLE seconds,
// so pings have been measured, and the peer left is avoided for 10 minutes, so
// this can't flip back and forth. Called with cs_vNodes held.
static const int64_t PING_SWITCH_MARGIN_USEC = 250 * 1000;
static const int64_t SYNC_PING_SETTLE = 2 * 60;
static void SwitchIfSyncNodeSlow(const vector<CNode*>& vNodesIn)
{
    if (pnodeSync == NULL)
        return;
    int64_t nNow = GetTime();
    if (nNow - nSyncNodeSince < SYNC_PING_SETTLE)
        return;
    int64_t nSyncPing = PeerPingUsec(pnodeSync);
    bool fSyncPreferred = IsPreferredSyncVersion(pnodeSync);
    int nAgreed = AgreedPeerHeight(vNodesIn, false, nNow);
    CNode* pnodeBest = NULL;
    BOOST_FOREACH(CNode* pnode, vNodesIn)
    {
        if (pnode == pnodeSync || pnode->fDisconnect || !CanSyncFrom(pnode) || pnode->nSyncAvoidUntil > nNow ||
            (fSyncPreferred && !IsPreferredSyncVersion(pnode)) ||
            !HeightAgreed(pnode, nAgreed) || PeerHeight(pnode) <= nBestHeight ||
            pnode->nMinPingUsecTime <= 0)
            continue;
        int64_t nPing = PeerPingUsec(pnode);
        if (nPing * 2 <= nSyncPing && nSyncPing - nPing >= PING_SWITCH_MARGIN_USEC &&
            (pnodeBest == NULL || nPing < PeerPingUsec(pnodeBest)))
            pnodeBest = pnode;
    }
    if (pnodeBest == NULL)
        return;
    printf("sync: %s best ping %d ms, %s (%s) is closer at %d ms, switching\n",
           pnodeSync->addrName.c_str(), (int)(nSyncPing / 1000),
           pnodeBest->addrName.c_str(), pnodeBest->strSubVer.c_str(), (int)(PeerPingUsec(pnodeBest) / 1000));
    pnodeSync->nSyncAvoidUntil = nNow + 10 * 60;
    pnodeSync->nSyncReleases++;
    pnodeSync = NULL;
    StartSync(vNodesIn);
}

// Catching up from an older wallet because no 3.0+ peer is connected: every
// couple of minutes, drop one older outbound peer that we aren't downloading
// from, so the connection thread dials a fresh address and may find a 3.0+
// node. The newest older peer goes, so the long-standing peers stay. Inbound
// peers, the sync peer and 3.0+ peers are never dropped, and at least 4
// outbound connections stay up. Called with cs_vNodes held.
static const int64_t SEEK_PREFERRED_INTERVAL = 2 * 60;
static void SeekPreferredSyncPeer(const vector<CNode*>& vNodesIn)
{
    static int64_t nLastSeek = 0;
    if (!fCatchingUp || pnodeSync == NULL || IsPreferredSyncVersion(pnodeSync))
        return;
    int64_t nNow = GetTime();
    if (nNow - nLastSeek < SEEK_PREFERRED_INTERVAL)
        return;
    int nOutbound = 0;
    CNode* pnodeDrop = NULL;
    BOOST_FOREACH(CNode* pnode, vNodesIn)
    {
        if (pnode->fDisconnect || !pnode->fSuccessfullyConnected)
            continue;
        if (IsPreferredSyncVersion(pnode))
            return;                 // UpgradeSyncNodeIfOld will move to it
        if (pnode->fInbound)
            continue;
        nOutbound++;
        if (pnode != pnodeSync && !pnode->fOneShot && !pnode->fAddedNode &&
            (pnodeDrop == NULL || pnode->nTimeConnected > pnodeDrop->nTimeConnected))
            pnodeDrop = pnode;
    }
    nLastSeek = nNow;
    if (pnodeDrop == NULL || nOutbound <= 4)
        return;
    printf("sync: no 3.0+ peer connected, dropping %s (%s) to look for one\n",
           pnodeDrop->addrName.c_str(), pnodeDrop->strSubVer.c_str());
    pnodeDrop->fDisconnect = true;
}

// Wakes the message handler when a whole message has arrived
static boost::mutex mutexMsgProc;
static boost::condition_variable condMsgProc;
static bool fMsgProcWake = false;

static void WakeMessageHandler()
{
    {
        boost::lock_guard<boost::mutex> lock(mutexMsgProc);
        fMsgProcWake = true;
    }
    condMsgProc.notify_one();
}

void ThreadMessageHandler2(void* parg)
{
    printf("ThreadMessageHandler started\n");
    SetThreadPriority(THREAD_PRIORITY_BELOW_NORMAL);
    while (!fShutdown)
    {
        vector<CNode*> vNodesCopy;
        {
            LOCK(cs_vNodes);
            vNodesCopy = vNodes;
            BOOST_FOREACH(CNode* pnode, vNodesCopy)
                pnode->AddRef();

            // Pick a peer to download the chain from if we don't have one, or
            // move on from one that has nothing more for us
            if (pnodeSync == NULL)
                StartSync(vNodesCopy);
            else
            {
                SwitchIfSyncNodeExhausted(vNodesCopy);
                if (pnodeSync)
                    UpgradeSyncNodeIfOld(vNodesCopy);
                if (pnodeSync)
                    SwitchIfSyncNodeSlow(vNodesCopy);
                SeekPreferredSyncPeer(vNodesCopy);
            }

            // Catching up: well behind the height our peers agree on. If
            // every peer is at about our height (or we have none), we're not.
            // A node whose newest block is under an hour old is never far
            // behind, so it always keeps handing out blocks, whatever heights
            // peers claim.
            int nAgreed = AgreedPeerHeight(vNodesCopy, false, GetTime(), false, true);
            bool fTipOld = nBestTimeUI < GetAdjustedTime() - 60 * 60;
            bool fNow = fTipOld && nAgreed >= 0 && nBestHeight < nAgreed - CATCHING_UP_BLOCKS;
            if (fNow != fCatchingUp)
                printf(fNow ? "Catching up: not handing out blocks until we're synced (us %d, peers %d)\n"
                            : "Caught up: handing out blocks again (us %d, peers %d)\n",
                       nBestHeight, nAgreed);
            // Sync buffers, queued blocks and database write buffers are freed
            // once caught up, but the process keeps the memory reserved unless
            // it's handed back: do that when sync finishes, then every 30 minutes
            static int64_t nLastRelease = 0;
            if ((fCatchingUp && !fNow) || (!fNow && GetTime() - nLastRelease > 30 * 60))
            {
                ReleaseFreeMemory();
                nLastRelease = GetTime();
            }
            fCatchingUp = fNow;
        }

        // Poll the connected nodes for messages
        CNode* pnodeTrickle = NULL;
        if (!vNodesCopy.empty())
            pnodeTrickle = vNodesCopy[GetRand(vNodesCopy.size())];
        // Whether any peer still has work queued once this round is done
        bool fMoreWork = false;
        BOOST_FOREACH(CNode* pnode, vNodesCopy)
        {
            // Receive messages
            {
                TRY_LOCK(pnode->cs_vRecv, lockRecv);
                if (lockRecv)
                {
                    unsigned int nRecvBefore = pnode->vRecv.size();
                    ProcessMessages(pnode);
                    // Something was processed and more is waiting, or blocks
                    // it asked for are still to be sent: go round again
                    // straight away instead of sleeping
                    if ((pnode->vRecv.size() != nRecvBefore && !pnode->vRecv.empty()) ||
                        (!pnode->vRecvGetData.empty() && pnode->vSend.size() < SendBufferSize()))
                        fMoreWork = true;
                }
            }
            if (fShutdown)
                return;

            // Send messages
            {
                TRY_LOCK(pnode->cs_vSend, lockSend);
                if (lockSend)
                    SendMessages(pnode, pnode == pnodeTrickle);
            }
            if (fShutdown)
                return;
        }

        {
            LOCK(cs_vNodes);
            BOOST_FOREACH(CNode* pnode, vNodesCopy)
                pnode->Release();
        }

        // Wait for more to do, unless there's more to do now. The wait ends
        // as soon as a whole message arrives (WakeMessageHandler): during
        // sync blocks often arrive one at a time, and each used to wait out
        // the rest of a 100 ms nap before it was processed, which held the
        // download to about 10 blocks a second.
        // Reduce vnThreadsRunning so StopNode has permission to exit while
        // we're sleeping, but we must always check fShutdown after doing this.
        vnThreadsRunning[THREAD_MESSAGEHANDLER]--;
        if (fMoreWork)
            MilliSleep(1);
        else
        {
            boost::unique_lock<boost::mutex> lock(mutexMsgProc);
            if (!fMsgProcWake)
                condMsgProc.wait_for(lock, boost::chrono::milliseconds(100));
            fMsgProcWake = false;
        }
        if (fRequestShutdown)
            StartShutdown();
        vnThreadsRunning[THREAD_MESSAGEHANDLER]++;
        if (fShutdown)
            return;
    }
}






bool BindListenPort(const CService &addrBind, string& strError)
{
    strError = "";
    int nOne = 1;

#ifdef WIN32
    // Initialize Windows Sockets
    WSADATA wsadata;
    int ret = WSAStartup(MAKEWORD(2,2), &wsadata);
    if (ret != NO_ERROR)
    {
        strError = strprintf("Error: TCP/IP socket library failed to start (WSAStartup returned error %d)", ret);
        printf("%s\n", strError.c_str());
        return false;
    }
#endif

    // Create socket for listening for incoming connections
#ifdef USE_IPV6
    struct sockaddr_storage sockaddr;
#else
    struct sockaddr sockaddr;
#endif
    socklen_t len = sizeof(sockaddr);
    if (!addrBind.GetSockAddr((struct sockaddr*)&sockaddr, &len))
    {
        strError = strprintf("Error: bind address family for %s not supported", addrBind.ToString().c_str());
        printf("%s\n", strError.c_str());
        return false;
    }

    SOCKET hListenSocket = socket(((struct sockaddr*)&sockaddr)->sa_family, SOCK_STREAM, IPPROTO_TCP);
    if (hListenSocket == INVALID_SOCKET)
    {
        strError = strprintf("Error: Couldn't open socket for incoming connections (socket returned error %d)", WSAGetLastError());
        printf("%s\n", strError.c_str());
        return false;
    }

#ifdef SO_NOSIGPIPE
    // Different way of disabling SIGPIPE on BSD
    setsockopt(hListenSocket, SOL_SOCKET, SO_NOSIGPIPE, (void*)&nOne, sizeof(int));
#endif

#ifndef WIN32
    // Allow binding if the port is still in TIME_WAIT state after
    // the program was closed and restarted.  Not an issue on windows.
    setsockopt(hListenSocket, SOL_SOCKET, SO_REUSEADDR, (void*)&nOne, sizeof(int));
#endif


#ifdef WIN32
    // Set to non-blocking, incoming connections will also inherit this
    if (ioctlsocket(hListenSocket, FIONBIO, (u_long*)&nOne) == SOCKET_ERROR)
#else
    if (fcntl(hListenSocket, F_SETFL, O_NONBLOCK) == SOCKET_ERROR)
#endif
    {
        strError = strprintf("Error: Couldn't set properties on socket for incoming connections (error %d)", WSAGetLastError());
        printf("%s\n", strError.c_str());
        return false;
    }

#ifdef USE_IPV6
    // some systems don't have IPV6_V6ONLY but are always v6only; others do have the option
    // and enable it by default or not. Try to enable it, if possible.
    if (addrBind.IsIPv6()) {
#ifdef IPV6_V6ONLY
#ifdef WIN32
        setsockopt(hListenSocket, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&nOne, sizeof(int));
#else
        setsockopt(hListenSocket, IPPROTO_IPV6, IPV6_V6ONLY, (void*)&nOne, sizeof(int));
#endif
#endif
#ifdef WIN32
        int nProtLevel = 10 /* PROTECTION_LEVEL_UNRESTRICTED */;
        int nParameterId = 23 /* IPV6_PROTECTION_LEVEl */;
        // this call is allowed to fail
        setsockopt(hListenSocket, IPPROTO_IPV6, nParameterId, (const char*)&nProtLevel, sizeof(int));
#endif
    }
#endif

    if (::bind(hListenSocket, (struct sockaddr*)&sockaddr, len) == SOCKET_ERROR)
    {
        int nErr = WSAGetLastError();
        if (nErr == WSAEADDRINUSE)
            strError = strprintf(_("Unable to bind to %s on this computer. 1337 is probably already running."), addrBind.ToString().c_str());
        else
            strError = strprintf(_("Unable to bind to %s on this computer (bind returned error %d, %s)"), addrBind.ToString().c_str(), nErr, strerror(nErr));
        printf("%s\n", strError.c_str());
        return false;
    }
    printf("Bound to %s\n", addrBind.ToString().c_str());

    // Listen for incoming connections
    if (listen(hListenSocket, SOMAXCONN) == SOCKET_ERROR)
    {
        strError = strprintf("Error: Listening for incoming connections failed (listen returned error %d)", WSAGetLastError());
        printf("%s\n", strError.c_str());
        return false;
    }

    vhListenSocket.push_back(hListenSocket);

    if (addrBind.IsRoutable() && fDiscover)
        AddLocal(addrBind, LOCAL_BIND);

    return true;
}

void static Discover()
{
    if (!fDiscover)
        return;

#ifdef WIN32
    // Get local host IP
    char pszHostName[1000] = "";
    if (gethostname(pszHostName, sizeof(pszHostName)) != SOCKET_ERROR)
    {
        vector<CNetAddr> vaddr;
        if (LookupHost(pszHostName, vaddr))
        {
            BOOST_FOREACH (const CNetAddr &addr, vaddr)
            {
                AddLocal(addr, LOCAL_IF);
            }
        }
    }
#else
    // Get local host ip
    struct ifaddrs* myaddrs;
    if (getifaddrs(&myaddrs) == 0)
    {
        for (struct ifaddrs* ifa = myaddrs; ifa != NULL; ifa = ifa->ifa_next)
        {
            if (ifa->ifa_addr == NULL) continue;
            if ((ifa->ifa_flags & IFF_UP) == 0) continue;
            if (strcmp(ifa->ifa_name, "lo") == 0) continue;
            if (strcmp(ifa->ifa_name, "lo0") == 0) continue;
            if (ifa->ifa_addr->sa_family == AF_INET)
            {
                struct sockaddr_in* s4 = (struct sockaddr_in*)(ifa->ifa_addr);
                CNetAddr addr(s4->sin_addr);
                if (AddLocal(addr, LOCAL_IF))
                    printf("IPv4 %s: %s\n", ifa->ifa_name, addr.ToString().c_str());
            }
#ifdef USE_IPV6
            else if (ifa->ifa_addr->sa_family == AF_INET6)
            {
                struct sockaddr_in6* s6 = (struct sockaddr_in6*)(ifa->ifa_addr);
                CNetAddr addr(s6->sin6_addr);
                if (AddLocal(addr, LOCAL_IF))
                    printf("IPv6 %s: %s\n", ifa->ifa_name, addr.ToString().c_str());
            }
#endif
        }
        freeifaddrs(myaddrs);
    }
#endif

    // (Our public address is learned from what peers report: LearnLocalFromPeer)
}

void StartNode(void* parg)
{
    // Make this thread recognisable as the startup thread
    RenameThread("1337-start");

    if (semOutbound == NULL) {
        // initialize semaphore
        int nMaxOutbound = min(MAX_OUTBOUND_CONNECTIONS, (int)GetArg("-maxconnections", 125));
        semOutbound = new CSemaphore(nMaxOutbound);
    }

    if (pnodeLocalHost == NULL)
        pnodeLocalHost = new CNode(INVALID_SOCKET, CAddress(CService("127.0.0.1", 0), nLocalServices));

    Discover();

    //
    // Start threads
    //

    if (!GetBoolArg("-dnsseed", true))
        printf("DNS seeding disabled\n");
    else
        if (!NewThread(ThreadDNSAddressSeed, NULL))
            printf("Error: NewThread(ThreadDNSAddressSeed) failed\n");

    // Map ports with UPnP
    if (fUseUPnP)
        MapPort();

    
    // Send and receive from sockets, accept connections
    if (!NewThread(ThreadSocketHandler, NULL))
        printf("Error: NewThread(ThreadSocketHandler) failed\n");

    // Initiate outbound connections from -addnode
    if (!NewThread(ThreadOpenAddedConnections, NULL))
        printf("Error: NewThread(ThreadOpenAddedConnections) failed\n");

    // Initiate outbound connections
    if (!NewThread(ThreadOpenConnections, NULL))
        printf("Error: NewThread(ThreadOpenConnections) failed\n");

    // Process messages
    if (!NewThread(ThreadMessageHandler, NULL))
        printf("Error: NewThread(ThreadMessageHandler) failed\n");

    // Dump network addresses
    if (!NewThread(ThreadDumpAddress, NULL))
        printf("Error; NewThread(ThreadDumpAddress) failed\n");

    // Mine proof-of-stake blocks in the background
    if (!GetBoolArg("-staking", true))
        printf("Staking disabled\n");
    else
        if (!NewThread(ThreadStakeMiner, pwalletMain))
            printf("Error: NewThread(ThreadStakeMiner) failed\n");
}

bool StopNode()
{
    printf("StopNode()\n");
    fShutdown = true;
    nTransactionsUpdated++;
    int64_t nStart = GetTime();
    if (semOutbound)
        for (int i=0; i<MAX_OUTBOUND_CONNECTIONS; i++)
            semOutbound->post();
    WaitForFindPeers();
    do
    {
        int nThreadsRunning = 0;
        for (int n = 0; n < THREAD_MAX; n++)
            nThreadsRunning += vnThreadsRunning[n];
        if (nThreadsRunning == 0)
            break;
        if (GetTime() - nStart > 20)
            break;
        MilliSleep(20);
    } while(true);
    if (vnThreadsRunning[THREAD_SOCKETHANDLER] > 0) printf("ThreadSocketHandler still running\n");
    if (vnThreadsRunning[THREAD_OPENCONNECTIONS] > 0) printf("ThreadOpenConnections still running\n");
    if (vnThreadsRunning[THREAD_MESSAGEHANDLER] > 0) printf("ThreadMessageHandler still running\n");
    if (vnThreadsRunning[THREAD_RPCLISTENER] > 0) printf("ThreadRPCListener still running\n");
    if (vnThreadsRunning[THREAD_RPCHANDLER] > 0) printf("ThreadsRPCServer still running\n");
#ifdef USE_UPNP
    if (vnThreadsRunning[THREAD_UPNP] > 0) printf("ThreadMapPort still running\n");
#endif
    if (vnThreadsRunning[THREAD_DNSSEED] > 0) printf("ThreadDNSAddressSeed still running\n");
    if (vnThreadsRunning[THREAD_ADDEDCONNECTIONS] > 0) printf("ThreadOpenAddedConnections still running\n");
    if (vnThreadsRunning[THREAD_DUMPADDRESS] > 0) printf("ThreadDumpAddresses still running\n");
    if (vnThreadsRunning[THREAD_STAKE_MINER] > 0) printf("ThreadStakeMiner still running\n");
    while (vnThreadsRunning[THREAD_MESSAGEHANDLER] > 0 || vnThreadsRunning[THREAD_RPCHANDLER] > 0)
        MilliSleep(20);
    MilliSleep(50);
    DumpAddresses();
    return true;
}

class CNetCleanup
{
public:
    CNetCleanup()
    {
    }
    ~CNetCleanup()
    {
        // Close sockets
        BOOST_FOREACH(CNode* pnode, vNodes)
            if (pnode->hSocket != INVALID_SOCKET)
                closesocket(pnode->hSocket);
        BOOST_FOREACH(SOCKET hListenSocket, vhListenSocket)
            if (hListenSocket != INVALID_SOCKET)
                if (closesocket(hListenSocket) == SOCKET_ERROR)
                    printf("closesocket(hListenSocket) failed with error %d\n", WSAGetLastError());

#ifdef WIN32
        // Shutdown Windows Sockets
        WSACleanup();
#endif
    }
}
instance_of_cnetcleanup;

void RelayTransaction(const CTransaction& tx, const uint256& hash)
{
    CDataStream ss(SER_NETWORK, PROTOCOL_VERSION);
    ss.reserve(10000);
    ss << tx;
    RelayTransaction(tx, hash, ss);
}

void RelayTransaction(const CTransaction& tx, const uint256& hash, const CDataStream& ss)
{
    CInv inv(MSG_TX, hash);
    {
        LOCK(cs_mapRelay);
        // Expire old relay messages
        while (!vRelayExpiration.empty() && vRelayExpiration.front().first < GetTime())
        {
            mapRelay.erase(vRelayExpiration.front().second);
            vRelayExpiration.pop_front();
        }

        // Save original serialized message so newer versions are preserved
        mapRelay.insert(std::make_pair(inv, ss));
        vRelayExpiration.push_back(std::make_pair(GetTime() + 15 * 60, inv));
    }

    RelayInventory(inv);
}
