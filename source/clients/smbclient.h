#ifndef SMBCLIENT_H
#define SMBCLIENT_H

#include <sys/socket.h>
#include <arpa/inet.h>
#include <time.h>
#include <string>
#include <vector>
#include <smb2/smb2.h>
#include <smb2/libsmb2.h>
#include "clients/remote_client.h"

#define SMB_CLIENT_MAX_FILENAME_LEN 256

class SmbClient : public RemoteClient
{
public:
	SmbClient();
	~SmbClient();
	int Connect(const std::string &url, const std::string &user, const std::string &pass);
	int Get(const std::string &outputfile, const std::string &path, uint64_t offset=0);
	int GetRange(const std::string &path, DataSink &sink, uint64_t size, uint64_t offset);
	int GetRange(void *fp, DataSink &sink, uint64_t size, uint64_t offset);
	const char *LastResponse();
	bool IsConnected() const;
	int Quit();
	// Get and GetRange allocate this as their read buffer. GetRange caps the
	// chunk further at the server-negotiated maximum read size.
	void SetReadBufferSize(uint32_t size) override { max_read_size = size; }

private:
	struct smb2_context *smb2;
	char response[1024];
	bool connected = false;
	// 64K read chunks: GetRange allocates one of these per parallel worker,
	// so the read buffer stays small to bound peak memory. GetRange further
	// caps it at the server-negotiated max read size.
	uint32_t max_read_size = 65536;
	uint32_t max_write_size = 1048576;
};

#endif
