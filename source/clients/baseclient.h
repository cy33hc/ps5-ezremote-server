#ifndef BASESERVER_H
#define BASESERVER_H

#include <string>
#include <vector>
#include <map>
#include "clients/remote_client.h"

#define HTTP_SUCCESS(x) (x >= 200 && x < 300)

#define EZ_BASECLIENT_USER_AGENT "Mozilla/5.0 (Windows NT 10.0; Win64; x64; rv:162.0) Gecko/20100101 Firefox/162.0"

class BaseClient : public RemoteClient
{
public:
    BaseClient();
    ~BaseClient();
    int Connect(const std::string &url, const std::string &username, const std::string &password);
	int Get(const std::string &outputfile, const std::string &path, uint64_t offset=0);
    int GetRange(const std::string &path, DataSink &sink, uint64_t size, uint64_t offset);
    std::string GetPath(std::string path1, std::string path2);
    std::string GetFullPath(std::string path1);
    const char *LastResponse();
    int Quit();
    bool IsConnected() const;
    void SetClientPathEncoding(bool enabled);
    void SetReferer(const std::string &referer) { this->referer = referer; }
    std::string GetReferer() { return this->referer; }
    void SetReadBufferSize(uint32_t size) override;
    uint32_t GetMaxIdleTimeout() const override;

protected:
    int SetCookies(httplib::Headers &headers);

    httplib::Client *client = nullptr;
    std::string base_path;
    std::string host_url;
    std::string referer;
    char response[512];
    bool connected = false;
    std::map<std::string, std::string> cookies;
    uint32_t read_buffer_size = 65536;
};

#endif
