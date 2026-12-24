#include "TunnelProtocol.h"

#include <string.h>
#include <limits.h>

static bool TunnelUtf8ToWideBuffer(const std::string& utf8, std::vector<WCHAR>& wide)
{
    wide.clear();
    if (utf8.empty())
    {
        return true;
    }
    if (utf8.size() > (size_t)INT_MAX)
    {
        return false;
    }
    int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), NULL, 0);
    if (needed <= 0)
    {
        return false;
    }
    wide.resize((size_t)needed);
    int written = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(),
                                      &wide[0], needed);
    if (written <= 0)
    {
        wide.clear();
        return false;
    }
    wide.resize((size_t)written);
    return true;
}

bool TunnelWideToUtf8(const std::wstring& wide, std::string& utf8)
{
    utf8.clear();
    if (wide.empty())
    {
        return true;
    }
    if (wide.size() > (size_t)INT_MAX)
    {
        return false;
    }
    int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), (int)wide.size(),
                                     NULL, 0, NULL, NULL);
    if (needed <= 0)
    {
        return false;
    }
    utf8.resize((size_t)needed);
    int written = WideCharToMultiByte(CP_UTF8, 0, wide.data(), (int)wide.size(),
                                      &utf8[0], needed, NULL, NULL);
    if (written <= 0)
    {
        utf8.clear();
        return false;
    }
    utf8.resize((size_t)written);
    return true;
}

bool TunnelWideToUtf8(const WCHAR* wide, std::string& utf8)
{
    utf8.clear();
    if (wide == NULL || wide[0] == 0)
    {
        return true;
    }
    int length = (int)wcslen(wide);
    int needed = WideCharToMultiByte(CP_UTF8, 0, wide, length, NULL, 0, NULL, NULL);
    if (needed <= 0)
    {
        return false;
    }
    utf8.resize((size_t)needed);
    int written = WideCharToMultiByte(CP_UTF8, 0, wide, length, &utf8[0], needed,
                                      NULL, NULL);
    if (written <= 0)
    {
        utf8.clear();
        return false;
    }
    utf8.resize((size_t)written);
    return true;
}

bool TunnelUtf8ToWide(const std::string& utf8, std::wstring& wide)
{
    wide.clear();
    std::vector<WCHAR> buffer;
    if (!TunnelUtf8ToWideBuffer(utf8, buffer))
    {
        return false;
    }
    if (!buffer.empty())
    {
        wide.assign(&buffer[0], buffer.size());
    }
    return true;
}

bool TunnelIsSupportedVariantType(VARTYPE vt)
{
    switch (vt)
    {
    case VT_EMPTY:
    case VT_I1:
    case VT_UI1:
    case VT_I2:
    case VT_UI2:
    case VT_I4:
    case VT_UI4:
    case VT_R4:
    case VT_R8:
    case VT_BOOL:
    case VT_BSTR:
    case VT_DATE:
        return true;
    default:
        return false;
    }
}

TunnelWriter::TunnelWriter()
{
}

void TunnelWriter::Clear()
{
    m_data.clear();
}

const TunnelBytes& TunnelWriter::Data() const
{
    return m_data;
}

TunnelBytes& TunnelWriter::Data()
{
    return m_data;
}

void TunnelWriter::WriteUInt8(unsigned char value)
{
    m_data.push_back(value);
}

void TunnelWriter::WriteUInt16(unsigned short value)
{
    m_data.push_back((unsigned char)(value & 0xFFu));
    m_data.push_back((unsigned char)((value >> 8) & 0xFFu));
}

void TunnelWriter::WriteUInt32(unsigned int value)
{
    m_data.push_back((unsigned char)(value & 0xFFu));
    m_data.push_back((unsigned char)((value >> 8) & 0xFFu));
    m_data.push_back((unsigned char)((value >> 16) & 0xFFu));
    m_data.push_back((unsigned char)((value >> 24) & 0xFFu));
}

void TunnelWriter::WriteInt32(int value)
{
    WriteUInt32((unsigned int)value);
}

void TunnelWriter::WriteFloat(float value)
{
    unsigned int bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    WriteUInt32(bits);
}

void TunnelWriter::WriteDouble(double value)
{
    unsigned char bytes[8];
    memcpy(bytes, &value, sizeof(bytes));
    WriteBytes(bytes, sizeof(bytes));
}

void TunnelWriter::WriteBytes(const void* data, size_t length)
{
    if (length == 0 || data == NULL)
    {
        return;
    }
    const unsigned char* bytes = (const unsigned char*)data;
    m_data.insert(m_data.end(), bytes, bytes + length);
}

void TunnelWriter::WriteString(const std::string& value)
{
    WriteUInt32((unsigned int)value.size());
    WriteBytes(value.data(), value.size());
}

void TunnelWriter::WriteFileTime(const FILETIME& value)
{
    WriteUInt32((unsigned int)value.dwLowDateTime);
    WriteUInt32((unsigned int)value.dwHighDateTime);
}

void TunnelWriter::WriteQuality(WORD value)
{
    WriteUInt16((unsigned short)value);
}

bool TunnelWriter::WriteVariant(const VARIANT& value)
{
    VARIANT* pv = const_cast<VARIANT*>(&value);
    VARTYPE vt = V_VT(pv);
    if (!TunnelIsSupportedVariantType(vt))
    {
        return false;
    }

    WriteUInt16((unsigned short)vt);

    switch (vt)
    {
    case VT_EMPTY:
        break;
    case VT_I1:
        WriteUInt8((unsigned char)V_I1(pv));
        break;
    case VT_UI1:
        WriteUInt8((unsigned char)V_UI1(pv));
        break;
    case VT_I2:
        WriteUInt16((unsigned short)V_I2(pv));
        break;
    case VT_UI2:
        WriteUInt16((unsigned short)V_UI2(pv));
        break;
    case VT_I4:
        WriteInt32((int)V_I4(pv));
        break;
    case VT_UI4:
        WriteUInt32((unsigned int)V_UI4(pv));
        break;
    case VT_R4:
        WriteFloat((float)V_R4(pv));
        break;
    case VT_R8:
        WriteDouble((double)V_R8(pv));
        break;
    case VT_BOOL:
        WriteUInt16(V_BOOL(pv) != VARIANT_FALSE ? 0xFFFFu : 0u);
        break;
    case VT_BSTR:
    {
        std::string utf8;
        if (V_BSTR(pv) != NULL)
        {
            if (!TunnelWideToUtf8(V_BSTR(pv), utf8))
            {
                utf8.clear();
            }
        }
        WriteString(utf8);
        break;
    }
    case VT_DATE:
        WriteDouble((double)V_DATE(pv));
        break;
    default:
        return false;
    }
    return true;
}

TunnelReader::TunnelReader(const TunnelBytes& data)
    : m_data(data.empty() ? NULL : &data[0]), m_length(data.size()), m_pos(0)
{
}

TunnelReader::TunnelReader(const unsigned char* data, size_t length)
    : m_data(data), m_length(length), m_pos(0)
{
}

bool TunnelReader::ReadUInt8(unsigned char& value)
{
    if (m_pos + 1 > m_length)
    {
        return false;
    }
    value = m_data[m_pos++];
    return true;
}

bool TunnelReader::ReadUInt16(unsigned short& value)
{
    if (m_pos + 2 > m_length)
    {
        return false;
    }
    value = (unsigned short)m_data[m_pos] |
            (unsigned short)((unsigned short)m_data[m_pos + 1] << 8);
    m_pos += 2;
    return true;
}

bool TunnelReader::ReadUInt32(unsigned int& value)
{
    if (m_pos + 4 > m_length)
    {
        return false;
    }
    value = (unsigned int)m_data[m_pos] |
            ((unsigned int)m_data[m_pos + 1] << 8) |
            ((unsigned int)m_data[m_pos + 2] << 16) |
            ((unsigned int)m_data[m_pos + 3] << 24);
    m_pos += 4;
    return true;
}

bool TunnelReader::ReadInt32(int& value)
{
    unsigned int raw = 0;
    if (!ReadUInt32(raw))
    {
        return false;
    }
    value = (int)raw;
    return true;
}

bool TunnelReader::ReadFloat(float& value)
{
    unsigned int bits = 0;
    if (!ReadUInt32(bits))
    {
        return false;
    }
    memcpy(&value, &bits, sizeof(value));
    return true;
}

bool TunnelReader::ReadDouble(double& value)
{
    unsigned char bytes[8];
    if (!ReadBytes(bytes, sizeof(bytes)))
    {
        return false;
    }
    memcpy(&value, bytes, sizeof(value));
    return true;
}

bool TunnelReader::ReadBytes(void* buffer, size_t length)
{
    if (length == 0)
    {
        return true;
    }
    if (buffer == NULL || m_pos + length > m_length || m_pos + length < m_pos)
    {
        return false;
    }
    memcpy(buffer, m_data + m_pos, length);
    m_pos += length;
    return true;
}

bool TunnelReader::ReadString(std::string& value)
{
    unsigned int length = 0;
    value.clear();
    if (!ReadUInt32(length))
    {
        return false;
    }
    if ((size_t)length > m_length - m_pos)
    {
        return false;
    }
    if (length > 0)
    {
        value.assign((const char*)(m_data + m_pos), (size_t)length);
        m_pos += (size_t)length;
    }
    return true;
}

bool TunnelReader::ReadFileTime(FILETIME& value)
{
    unsigned int low = 0;
    unsigned int high = 0;
    if (!ReadUInt32(low) || !ReadUInt32(high))
    {
        return false;
    }
    value.dwLowDateTime = (DWORD)low;
    value.dwHighDateTime = (DWORD)high;
    return true;
}

bool TunnelReader::ReadQuality(WORD& value)
{
    unsigned short raw = 0;
    if (!ReadUInt16(raw))
    {
        return false;
    }
    value = (WORD)raw;
    return true;
}

bool TunnelReader::ReadVariant(VARIANT& value)
{
    VariantInit(&value);
    unsigned short rawType = 0;
    if (!ReadUInt16(rawType))
    {
        return false;
    }
    VARTYPE vt = (VARTYPE)rawType;
    if (!TunnelIsSupportedVariantType(vt))
    {
        return false;
    }

    switch (vt)
    {
    case VT_EMPTY:
        V_VT(&value) = VT_EMPTY;
        break;
    case VT_I1:
    {
        unsigned char raw = 0;
        if (!ReadUInt8(raw))
        {
            return false;
        }
        V_I1(&value) = (signed char)raw;
        V_VT(&value) = VT_I1;
        break;
    }
    case VT_UI1:
    {
        unsigned char raw = 0;
        if (!ReadUInt8(raw))
        {
            return false;
        }
        V_UI1(&value) = raw;
        V_VT(&value) = VT_UI1;
        break;
    }
    case VT_I2:
    {
        unsigned short raw = 0;
        if (!ReadUInt16(raw))
        {
            return false;
        }
        V_I2(&value) = (short)raw;
        V_VT(&value) = VT_I2;
        break;
    }
    case VT_UI2:
    {
        unsigned short raw = 0;
        if (!ReadUInt16(raw))
        {
            return false;
        }
        V_UI2(&value) = raw;
        V_VT(&value) = VT_UI2;
        break;
    }
    case VT_I4:
    {
        int raw = 0;
        if (!ReadInt32(raw))
        {
            return false;
        }
        V_I4(&value) = (LONG)raw;
        V_VT(&value) = VT_I4;
        break;
    }
    case VT_UI4:
    {
        unsigned int raw = 0;
        if (!ReadUInt32(raw))
        {
            return false;
        }
        V_UI4(&value) = (ULONG)raw;
        V_VT(&value) = VT_UI4;
        break;
    }
    case VT_R4:
    {
        float raw = 0.0f;
        if (!ReadFloat(raw))
        {
            return false;
        }
        V_R4(&value) = raw;
        V_VT(&value) = VT_R4;
        break;
    }
    case VT_R8:
    {
        double raw = 0.0;
        if (!ReadDouble(raw))
        {
            return false;
        }
        V_R8(&value) = raw;
        V_VT(&value) = VT_R8;
        break;
    }
    case VT_BOOL:
    {
        unsigned short raw = 0;
        if (!ReadUInt16(raw))
        {
            return false;
        }
        V_BOOL(&value) = raw != 0 ? VARIANT_TRUE : VARIANT_FALSE;
        V_VT(&value) = VT_BOOL;
        break;
    }
    case VT_BSTR:
    {
        std::string utf8;
        if (!ReadString(utf8))
        {
            return false;
        }
        std::vector<WCHAR> wide;
        if (!TunnelUtf8ToWideBuffer(utf8, wide))
        {
            return false;
        }
        BSTR bstr = SysAllocStringLen(wide.empty() ? L"" : &wide[0],
                                      (UINT)wide.size());
        if (bstr == NULL)
        {
            return false;
        }
        V_BSTR(&value) = bstr;
        V_VT(&value) = VT_BSTR;
        break;
    }
    case VT_DATE:
    {
        double raw = 0.0;
        if (!ReadDouble(raw))
        {
            return false;
        }
        V_DATE(&value) = raw;
        V_VT(&value) = VT_DATE;
        break;
    }
    default:
        return false;
    }
    return true;
}

bool TunnelReader::AtEnd() const
{
    return m_pos == m_length;
}

size_t TunnelReader::Remaining() const
{
    return m_length - m_pos;
}

void TunnelEncodeStringList(const std::vector<std::string>& list, TunnelBytes& payload)
{
    TunnelWriter writer;
    writer.WriteUInt32((unsigned int)list.size());
    for (size_t i = 0; i < list.size(); ++i)
    {
        writer.WriteString(list[i]);
    }
    payload = writer.Data();
}

bool TunnelDecodeStringList(const TunnelBytes& payload, std::vector<std::string>& list)
{
    list.clear();
    TunnelReader reader(payload);
    unsigned int count = 0;
    if (!reader.ReadUInt32(count))
    {
        return false;
    }
    if (count > 1000000u)
    {
        return false;
    }
    list.reserve((size_t)count);
    for (unsigned int i = 0; i < count; ++i)
    {
        std::string item;
        if (!reader.ReadString(item))
        {
            list.clear();
            return false;
        }
        list.push_back(item);
    }
    if (!reader.AtEnd())
    {
        list.clear();
        return false;
    }
    return true;
}

void TunnelEncodeBrowseItemList(const std::vector<TunnelBrowseItem>& list,
                                TunnelBytes& payload)
{
    TunnelWriter writer;
    writer.WriteUInt32((unsigned int)list.size());
    for (size_t i = 0; i < list.size(); ++i)
    {
        writer.WriteString(list[i].itemId);
        writer.WriteString(list[i].browseName);
    }
    payload = writer.Data();
}

bool TunnelDecodeBrowseItemList(const TunnelBytes& payload,
                                std::vector<TunnelBrowseItem>& list)
{
    list.clear();
    TunnelReader reader(payload);
    unsigned int count = 0;
    if (!reader.ReadUInt32(count))
    {
        return false;
    }
    if (count > 1000000u)
    {
        return false;
    }
    list.reserve((size_t)count);
    for (unsigned int i = 0; i < count; ++i)
    {
        TunnelBrowseItem item;
        if (!reader.ReadString(item.itemId) || !reader.ReadString(item.browseName))
        {
            list.clear();
            return false;
        }
        list.push_back(item);
    }
    if (!reader.AtEnd())
    {
        list.clear();
        return false;
    }
    return true;
}

void TunnelEncodeBrowseTreeList(const std::vector<TunnelBrowseItem>& list,
                                TunnelBytes& payload)
{
    TunnelWriter writer;
    writer.WriteUInt32((unsigned int)list.size());
    for (size_t i = 0; i < list.size(); ++i)
    {
        writer.WriteString(list[i].itemId);
        writer.WriteString(list[i].browseName);
        writer.WriteUInt32((unsigned int)list[i].pathSegments.size());
        for (size_t j = 0; j < list[i].pathSegments.size(); ++j)
        {
            writer.WriteString(list[i].pathSegments[j]);
        }
    }
    payload = writer.Data();
}

bool TunnelDecodeBrowseTreeList(const TunnelBytes& payload,
                                std::vector<TunnelBrowseItem>& list)
{
    list.clear();
    TunnelReader reader(payload);
    unsigned int count = 0;
    if (!reader.ReadUInt32(count) || count > 1000000u)
    {
        return false;
    }
    list.reserve((size_t)count);
    for (unsigned int i = 0; i < count; ++i)
    {
        TunnelBrowseItem item;
        if (!reader.ReadString(item.itemId) || !reader.ReadString(item.browseName))
        {
            list.clear();
            return false;
        }
        unsigned int pathCount = 0;
        if (!reader.ReadUInt32(pathCount) || pathCount > 256u)
        {
            list.clear();
            return false;
        }
        item.pathSegments.reserve((size_t)pathCount);
        for (unsigned int j = 0; j < pathCount; ++j)
        {
            std::string segment;
            if (!reader.ReadString(segment))
            {
                list.clear();
                return false;
            }
            item.pathSegments.push_back(segment);
        }
        list.push_back(item);
    }
    if (!reader.AtEnd())
    {
        list.clear();
        return false;
    }
    return true;
}

bool TunnelSendAll(SOCKET s, const void* data, size_t length, volatile LONG* stopFlag)
{
    const unsigned char* bytes = (const unsigned char*)data;
    size_t sent = 0;
    while (sent < length)
    {
        if (stopFlag != NULL && InterlockedCompareExchange(stopFlag, 1, 1) != 0)
        {
            return false;
        }
        size_t chunk = length - sent;
        if (chunk > 65536u)
        {
            chunk = 65536u;
        }
        int n = send(s, (const char*)(bytes + sent), (int)chunk, 0);
        if (n > 0)
        {
            sent += (size_t)n;
            continue;
        }
        if (n == SOCKET_ERROR)
        {
            int err = WSAGetLastError();
            if (err == WSAEINTR)
            {
                continue;
            }
            if (err == WSAEWOULDBLOCK || err == WSAETIMEDOUT)
            {
                if (stopFlag != NULL && InterlockedCompareExchange(stopFlag, 1, 1) != 0)
                {
                    return false;
                }
                Sleep(1);
                continue;
            }
        }
        return false;
    }
    return true;
}

bool TunnelRecvAll(SOCKET s, void* data, size_t length, volatile LONG* stopFlag)
{
    unsigned char* bytes = (unsigned char*)data;
    size_t received = 0;
    while (received < length)
    {
        if (stopFlag != NULL && InterlockedCompareExchange(stopFlag, 1, 1) != 0)
        {
            return false;
        }
        size_t chunk = length - received;
        if (chunk > 65536u)
        {
            chunk = 65536u;
        }
        int n = recv(s, (char*)(bytes + received), (int)chunk, 0);
        if (n > 0)
        {
            received += (size_t)n;
            continue;
        }
        if (n == 0)
        {
            return false;
        }
        int err = WSAGetLastError();
        if (err == WSAEINTR)
        {
            continue;
        }
        if (err == WSAEWOULDBLOCK || err == WSAETIMEDOUT)
        {
            if (stopFlag != NULL && InterlockedCompareExchange(stopFlag, 1, 1) != 0)
            {
                return false;
            }
            Sleep(1);
            continue;
        }
        return false;
    }
    return true;
}

bool TunnelSendFrame(SOCKET s, unsigned char msgType, const TunnelBytes& payload,
                     volatile LONG* stopFlag)
{
    if (payload.size() > (size_t)TUNNEL_MAX_PAYLOAD)
    {
        return false;
    }
    unsigned int length = (unsigned int)payload.size();
    unsigned char header[TUNNEL_HEADER_SIZE];
    header[0] = TUNNEL_MAGIC_0;
    header[1] = TUNNEL_MAGIC_1;
    header[2] = (unsigned char)((length >> 24) & 0xFFu);
    header[3] = (unsigned char)((length >> 16) & 0xFFu);
    header[4] = (unsigned char)((length >> 8) & 0xFFu);
    header[5] = (unsigned char)(length & 0xFFu);
    header[6] = msgType;
    if (!TunnelSendAll(s, header, sizeof(header), stopFlag))
    {
        return false;
    }
    if (!payload.empty())
    {
        if (!TunnelSendAll(s, &payload[0], payload.size(), stopFlag))
        {
            return false;
        }
    }
    return true;
}

bool TunnelRecvFrame(SOCKET s, unsigned char* msgType, TunnelBytes* payload,
                     volatile LONG* stopFlag)
{
    if (msgType == NULL || payload == NULL)
    {
        return false;
    }
    payload->clear();
    unsigned char header[TUNNEL_HEADER_SIZE];
    if (!TunnelRecvAll(s, header, sizeof(header), stopFlag))
    {
        return false;
    }
    if (header[0] != TUNNEL_MAGIC_0 || header[1] != TUNNEL_MAGIC_1)
    {
        return false;
    }
    unsigned int length = ((unsigned int)header[2] << 24) |
                          ((unsigned int)header[3] << 16) |
                          ((unsigned int)header[4] << 8) |
                          (unsigned int)header[5];
    if (length > TUNNEL_MAX_PAYLOAD)
    {
        return false;
    }
    *msgType = header[6];
    if (length > 0)
    {
        payload->resize((size_t)length);
        if (!TunnelRecvAll(s, &(*payload)[0], (size_t)length, stopFlag))
        {
            payload->clear();
            return false;
        }
    }
    return true;
}

int TunnelSocketReadable(SOCKET s, DWORD timeoutMs)
{
    fd_set readSet;
    FD_ZERO(&readSet);
    FD_SET(s, &readSet);
    struct timeval tv;
    tv.tv_sec = (long)(timeoutMs / 1000);
    tv.tv_usec = (long)((timeoutMs % 1000) * 1000);
    int result = select(0, &readSet, NULL, NULL, &tv);
    if (result == SOCKET_ERROR)
    {
        return -1;
    }
    if (result > 0 && FD_ISSET(s, &readSet))
    {
        return 1;
    }
    return 0;
}

void TunnelInterruptibleSleep(DWORD milliseconds, volatile LONG* stopFlag)
{
    DWORD start = GetTickCount();
    for (;;)
    {
        if (stopFlag != NULL && InterlockedCompareExchange(stopFlag, 1, 1) != 0)
        {
            return;
        }
        DWORD elapsed = GetTickCount() - start;
        if (elapsed >= milliseconds)
        {
            return;
        }
        DWORD remaining = milliseconds - elapsed;
        Sleep(remaining > 100u ? 100u : remaining);
    }
}
