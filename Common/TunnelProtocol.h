#ifndef TUNNEL_PROTOCOL_H
#define TUNNEL_PROTOCOL_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <windows.h>
#include <ole2.h>
#include <oleauto.h>

#include <string>
#include <vector>

/*
 * Binary framing used by both TunnelServer and TunnelClient:
 *
 *   [Magic: 2 bytes 0x54 0x4F]["TO"]
 *   [Length: 4 bytes, network byte order, payload size]
 *   [MsgType: 1 byte]
 *   [Payload: Length bytes]
 *
 * Payload scalar values are encoded in little-endian order. Strings are
 * encoded as a 32-bit byte length followed by UTF-8 bytes (no terminator).
 */

#define TUNNEL_MAGIC_0 ((unsigned char)0x54)
#define TUNNEL_MAGIC_1 ((unsigned char)0x4F)
#define TUNNEL_HEADER_SIZE 7
#define TUNNEL_MAX_PAYLOAD (64u * 1024u * 1024u)

enum TunnelMessageType
{
    MSG_HEARTBEAT    = 1,
    MSG_BROWSE_REQ   = 2,
    MSG_BROWSE_RESP  = 3,
    MSG_SUBSCRIBE_REQ = 4,
    MSG_DATA_CHANGE  = 5,
    MSG_WRITE_REQ    = 6,
    MSG_WRITE_RESP   = 7,
    /* Structured browse response: (itemId, browseName) pairs.  Kept as a
     * separate message type so older clients/servers using MSG_BROWSE_RESP
     * with a plain string list remain compatible. */
    MSG_BROWSE_RESP_ITEMS = 8,
    /* Subscribe acknowledgement sent by TunnelServer after AddItems /
     * SetActiveState.  Older clients ignore unknown message types; newer
     * clients use it only for diagnostics and never require it (an older
     * server may not send it). */
    MSG_SUBSCRIBE_ACK = 9,
    /* Tree-aware browse response: itemId + browseName + explicit display
     * path segments.  The path comes from the remote server's hierarchical
     * browse and is not reconstructed by splitting itemId, so branch names
     * that contain the separator, both Zond./Зонд. roots and intermediate
     * sorting nodes survive the TunnelServer -> LightOPC round trip.  Live
     * Zond2006 profile: 15,696 tags (7,848 per root), DATA_CHANGE 0x00C0. */
    MSG_BROWSE_RESP_TREE = 10
};

/* Optional payload byte for MSG_BROWSE_REQ: ask the server for
 * MSG_BROWSE_RESP_ITEMS instead of the legacy string list. */
#define TUNNEL_BROWSE_REQ_ITEMS ((unsigned char)1)
/* Ask for MSG_BROWSE_RESP_TREE with explicit display path segments. */
#define TUNNEL_BROWSE_REQ_TREE  ((unsigned char)2)

typedef std::vector<unsigned char> TunnelBytes;

struct TunnelBrowseItem
{
    /* Exact ItemID returned by the remote OPC server's GetItemID/FLAT
     * enumeration: UTF-8, never trimmed or whitespace-collapsed. */
    std::string itemId;
    /* Enumerated browse/display name: suitable for the UI tree only, never
     * sent to AddItems() in place of itemId. */
    std::string browseName;
    /* Optional UTF-8 display path from the remote browse tree, including the
     * leaf.  Empty means "derive the display path from itemId" (legacy or
     * flat namespace). */
    std::vector<std::string> pathSegments;

    TunnelBrowseItem() {}
    TunnelBrowseItem(const std::string& id, const std::string& name)
        : itemId(id), browseName(name) {}
};

bool TunnelWideToUtf8(const std::wstring& wide, std::string& utf8);
bool TunnelWideToUtf8(const WCHAR* wide, std::string& utf8);
bool TunnelUtf8ToWide(const std::string& utf8, std::wstring& wide);

bool TunnelIsSupportedVariantType(VARTYPE vt);

class TunnelWriter
{
public:
    TunnelWriter();

    void Clear();
    const TunnelBytes& Data() const;
    TunnelBytes& Data();

    void WriteUInt8(unsigned char value);
    void WriteUInt16(unsigned short value);
    void WriteUInt32(unsigned int value);
    void WriteInt32(int value);
    void WriteFloat(float value);
    void WriteDouble(double value);
    void WriteBytes(const void* data, size_t length);
    void WriteString(const std::string& value);
    void WriteFileTime(const FILETIME& value);
    void WriteQuality(WORD value);
    bool WriteVariant(const VARIANT& value);

private:
    TunnelBytes m_data;
};

class TunnelReader
{
public:
    explicit TunnelReader(const TunnelBytes& data);
    TunnelReader(const unsigned char* data, size_t length);

    bool ReadUInt8(unsigned char& value);
    bool ReadUInt16(unsigned short& value);
    bool ReadUInt32(unsigned int& value);
    bool ReadInt32(int& value);
    bool ReadFloat(float& value);
    bool ReadDouble(double& value);
    bool ReadBytes(void* buffer, size_t length);
    bool ReadString(std::string& value);
    bool ReadFileTime(FILETIME& value);
    bool ReadQuality(WORD& value);
    bool ReadVariant(VARIANT& value);

    bool AtEnd() const;
    size_t Remaining() const;

private:
    const unsigned char* m_data;
    size_t m_length;
    size_t m_pos;
};

void TunnelEncodeStringList(const std::vector<std::string>& list, TunnelBytes& payload);
bool TunnelDecodeStringList(const TunnelBytes& payload, std::vector<std::string>& list);

void TunnelEncodeBrowseItemList(const std::vector<TunnelBrowseItem>& list, TunnelBytes& payload);
bool TunnelDecodeBrowseItemList(const TunnelBytes& payload, std::vector<TunnelBrowseItem>& list);
void TunnelEncodeBrowseTreeList(const std::vector<TunnelBrowseItem>& list, TunnelBytes& payload);
bool TunnelDecodeBrowseTreeList(const TunnelBytes& payload, std::vector<TunnelBrowseItem>& list);

bool TunnelSendAll(SOCKET s, const void* data, size_t length, volatile LONG* stopFlag);
bool TunnelRecvAll(SOCKET s, void* data, size_t length, volatile LONG* stopFlag);

bool TunnelSendFrame(SOCKET s, unsigned char msgType, const TunnelBytes& payload,
                     volatile LONG* stopFlag);
bool TunnelRecvFrame(SOCKET s, unsigned char* msgType, TunnelBytes* payload,
                     volatile LONG* stopFlag);

/* Returns 1 when readable, 0 on timeout, -1 on socket error. */
int TunnelSocketReadable(SOCKET s, DWORD timeoutMs);

void TunnelInterruptibleSleep(DWORD milliseconds, volatile LONG* stopFlag);

#endif
