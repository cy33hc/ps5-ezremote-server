// #include <orbis/UserService.h>
// #include <orbis/Net.h>
#include <string>
#include <cstring>
#include <map>
#include <vector>
#include <deque>
#include <regex>
#include <shared_mutex>
#include <stdlib.h>
#include <json-c/json.h>
#include "server/http_server.h"
#include "config.h"
#include "fs.h"
#include "json_object_ref.h"
#include "crypt.h"
#include "base64.h"
#include "util.h"

extern "C"
{
#include "inifile.h"
}

#define APP_ID "ezremote-client"
#define DATA_PATH "/data/homebrew/" APP_ID
#define CONFIG_INI_FILE DATA_PATH "/config.ini"
#define CONFIG_HTTP_SERVER "HttpServer"
#define CONFIG_EZREMOTE_CLIENT_PORT "http_server_port"

static std::map<std::string, std::shared_ptr<PackageInstallData>> pkg_install_history;
std::deque<BgDownloadData> bg_download_list;

unsigned char cipher_key[32] = {'s', '5', 'v', '8', 'y', '/', 'B', '?', 'E', '(', 'H', '+', 'M', 'b', 'Q', 'e', 'T', 'h', 'W', 'm', 'Z', 'q', '4', 't', '7', 'w', '9', 'z', '$', 'C', '&', 'F'};
unsigned char cipher_iv[16] = {'Y', 'p', '3', 's', '6', 'v', '9', 'y', '$', 'B', '&', 'E', ')', 'H', '@', 'M'};

std::shared_mutex pkg_mutex_;
std::shared_mutex download_mutex_;
uint64_t *g_bytes_transfered;

namespace CONFIG
{
    int Encrypt(const std::string &text, std::string &encrypt_text)
    {
        unsigned char tmp_encrypt_text[text.length() * 2];
        int encrypt_text_len;
        memset(tmp_encrypt_text, 0, sizeof(tmp_encrypt_text));
        int ret = openssl_encrypt((unsigned char *)text.c_str(), text.length(), cipher_key, cipher_iv, tmp_encrypt_text, &encrypt_text_len);
        if (ret == 0)
            return 0;
        return Base64::Encode(std::string((const char *)tmp_encrypt_text, encrypt_text_len), encrypt_text);
    }

    int Decrypt(const std::string &text, std::string &decrypt_text)
    {
        std::string tmp_decode_text;
        int ret = Base64::Decode(text, tmp_decode_text);
        if (ret == 0)
            return 0;

        unsigned char tmp_decrypt_text[tmp_decode_text.length() * 2];
        int decrypt_text_len;
        memset(tmp_decrypt_text, 0, sizeof(tmp_decrypt_text));
        ret = openssl_decrypt((unsigned char *)tmp_decode_text.c_str(), tmp_decode_text.length(), cipher_key, cipher_iv, tmp_decrypt_text, &decrypt_text_len);
        if (ret == 0)
            return 0;

        decrypt_text.clear();
        decrypt_text.append(std::string((const char *)tmp_decrypt_text, decrypt_text_len));

        return 1;
    }

    void LoadConfig()
    {
        OpenIniFile(CONFIG_INI_FILE);
        ezremote_client_port = ReadInt(CONFIG_HTTP_SERVER, CONFIG_EZREMOTE_CLIENT_PORT, 9090);
        CloseIniFile();
    }

	std::shared_ptr<PackageInstallData> GetPackageInstallHostData(const std::string &hash)
	{
        std::shared_lock<std::shared_mutex> lock(pkg_mutex_);
        auto it = pkg_install_history.find(hash);
        if (it == pkg_install_history.end())
            return nullptr;
        return it->second;
	}

	void AddPackageInstallHostData(const std::string &hash, PackageInstallData pkg_data)
	{
		std::unique_lock<std::shared_mutex> lock(pkg_mutex_);
		pkg_install_history[hash] = std::make_shared<PackageInstallData>(pkg_data);
	}

	void RemovePackageInstallHostData(const std::string &hash)
	{
		std::unique_lock<std::shared_mutex> lock(pkg_mutex_);
		pkg_install_history.erase(hash);
	}

    void LoadPackageInstallHostData()
    {
        if (FS::FileExists(PKG_INSTALL_HISTORY_PATH))
        {
            json_object *jobj = json_object_from_file(PKG_INSTALL_HISTORY_PATH);
            if (jobj == nullptr)
                return;
            
            JsonObjectRef jobj_ref(jobj);
            struct array_list *history_list = json_object_get_array(jobj);
            if (history_list == nullptr)
            {
                return;
            }

            for (size_t history_idx = 0; history_idx < history_list->length; ++history_idx)
            {
                PackageInstallData history_item;

                json_object *history_item_obj = (json_object *)array_list_get_idx(history_list, history_idx);
                std::string hash = JsonGetString(history_item_obj, "hash");
                history_item.host_info.url = JsonGetString(history_item_obj, "url");
                history_item.path = JsonGetString(history_item_obj, "path");
                // Absent in history files written before the referer existed.
                history_item.host_info.referer = JsonGetString(history_item_obj, "referer");
                history_item.host_info.username = JsonGetString(history_item_obj, "username");
                std::string encrypted_password = JsonGetString(history_item_obj, "password");
                history_item.host_info.type = json_object_get_int(json_object_object_get(history_item_obj, "type"));
                history_item.timestamp = json_object_get_uint64(json_object_object_get(history_item_obj, "timestamp"));
                history_item.size = json_object_get_uint64(json_object_object_get(history_item_obj, "file_size"));

                if (history_item.host_info.type == CLIENT_TYPE_HTTP_SERVER)
		        {
                    history_item.host_info.http_server_type = JsonGetString(history_item_obj, "http_server_type");
                }

                int ret = Decrypt(encrypted_password, history_item.host_info.password);
                if (ret == 0)
                {
                    history_item.host_info.password = encrypted_password;
                }
                AddPackageInstallHostData(hash, history_item);
            }
        }
    }

    void SavePackageInstallHostData()
    {
        std::unique_lock<std::shared_mutex> lock(pkg_mutex_);

        if (!FS::FolderExists(DATA_PATH))
        {
            FS::MkDirs(DATA_PATH);
        }

        json_object *history_list = json_object_new_array();
        JsonObjectRef jobj_ref(history_list);
        uint64_t current_time = Util::GetTick();

        for (auto it = pkg_install_history.begin(); it != pkg_install_history.end();)
        {
            if (current_time - it->second->timestamp < MAX_PKG_HISTORY_RETENTION)
            {
                json_object *history_item_obj = json_object_new_object();
                json_object_object_add(history_item_obj, "hash", json_object_new_string(it->first.c_str()));
                json_object_object_add(history_item_obj, "url", json_object_new_string(it->second->host_info.url.c_str()));
                json_object_object_add(history_item_obj, "path", json_object_new_string(it->second->path.c_str()));
                json_object_object_add(history_item_obj, "username", json_object_new_string(it->second->host_info.username.c_str()));
                json_object_object_add(history_item_obj, "type", json_object_new_int(it->second->host_info.type));
                json_object_object_add(history_item_obj, "timestamp", json_object_new_uint64(it->second->timestamp));
                json_object_object_add(history_item_obj, "file_size", json_object_new_uint64(it->second->size));
                if (it->second->host_info.type == CLIENT_TYPE_HTTP_SERVER)
                {
                    json_object_object_add(history_item_obj, "http_server_type", json_object_new_string(it->second->host_info.http_server_type.c_str()));
                }
                if (!it->second->host_info.referer.empty())
                {
                    json_object_object_add(history_item_obj, "referer", json_object_new_string(it->second->host_info.referer.c_str()));
                }

                std::string encrypted_password;
                if (!it->second->host_info.password.empty())
                {
                    Encrypt(it->second->host_info.password, encrypted_password);
                }
                json_object_object_add(history_item_obj, "password", json_object_new_string(encrypted_password.c_str()));

                json_object_array_add(history_list, history_item_obj);
                ++it;
            }
            else
            {
                it = pkg_install_history.erase(it);
            }
        }
        
        json_object_to_file(PKG_INSTALL_HISTORY_PATH, history_list);
    }

	void AddBgDownloadData(BgDownloadData pkg_data)
	{
		std::unique_lock<std::shared_mutex> lock(download_mutex_);
		bg_download_list.push_back(pkg_data);
	}

    void LoadBgDownloadData()
    {
        if (FS::FileExists(BG_DOWNLOAD_HISTORY_PATH))
        {
            json_object *jobj = json_object_from_file(BG_DOWNLOAD_HISTORY_PATH);
            if (jobj == nullptr)
                return;
            
            JsonObjectRef jobj_ref(jobj);
            struct array_list *history_list = json_object_get_array(jobj);
            if (history_list == nullptr)
            {
                return;
            }

            for (size_t history_idx = 0; history_idx < history_list->length; ++history_idx)
            {
                BgDownloadData history_item;

                json_object *history_item_obj = (json_object *)array_list_get_idx(history_list, history_idx);
                history_item.host_info.type = json_object_get_int(json_object_object_get(history_item_obj, "type"));
                history_item.host_info.url = JsonGetString(history_item_obj, "url");
                history_item.host_info.username = JsonGetString(history_item_obj, "username");
                std::string encrypted_password = JsonGetString(history_item_obj, "password");

                if (history_item.host_info.type == CLIENT_TYPE_HTTP_SERVER)
		        {
                    history_item.host_info.http_server_type = JsonGetString(history_item_obj, "http_server_type");
                }

                int ret = Decrypt(encrypted_password, history_item.host_info.password);
                if (ret == 0)
                {
                    history_item.host_info.password = encrypted_password;
                }

                history_item.src_path = JsonGetString(history_item_obj, "src_path");
                // Absent in history files written before the referer existed.
                history_item.host_info.referer = JsonGetString(history_item_obj, "referer");
                history_item.dest_path = JsonGetString(history_item_obj, "dest_path");
                history_item.file_size = json_object_get_uint64(json_object_object_get(history_item_obj, "file_size"));
                history_item.bytes_transfered = json_object_get_uint64(json_object_object_get(history_item_obj, "bytes_transfered"));
                history_item.state = static_cast<DownloadState>(json_object_get_int(json_object_object_get(history_item_obj, "state")));
                history_item.id = json_object_get_uint64(json_object_object_get(history_item_obj, "id"));
                history_item.timestamp = json_object_get_uint64(json_object_object_get(history_item_obj, "timestamp"));
                history_item.failed_attempts = json_object_get_int(json_object_object_get(history_item_obj, "failed_attempts"));

                // Optional per-download settings; history files written before
                // they existed leave them at the -1 "not set" sentinel.
                json_object *retries_obj = json_object_object_get(history_item_obj, "retries");
                if (retries_obj != nullptr)
                    history_item.retries = json_object_get_int(retries_obj);
                json_object *threads_obj = json_object_object_get(history_item_obj, "num_of_threads");
                if (threads_obj != nullptr)
                    history_item.num_of_threads = json_object_get_int(threads_obj);

                AddBgDownloadData(history_item);
            }
        }
    }

    void SaveBgDownloadData()
    {
        std::unique_lock<std::shared_mutex> lock(download_mutex_);

        if (!FS::FolderExists(DATA_PATH))
        {
            FS::MkDirs(DATA_PATH);
        }

        json_object *history_list = json_object_new_array();
        JsonObjectRef jobj_ref(history_list);
        uint64_t current_time = Util::GetTick();

        for (auto it = bg_download_list.begin(); it != bg_download_list.end(); ++it)
        {
            if (current_time - it->timestamp < MAX_PKG_HISTORY_RETENTION)
            {
                json_object *history_item_obj = json_object_new_object();
                json_object_object_add(history_item_obj, "type", json_object_new_int(it->host_info.type));
                json_object_object_add(history_item_obj, "url", json_object_new_string(it->host_info.url.c_str()));
                if (it->host_info.type == CLIENT_TYPE_HTTP_SERVER)
                {
                    json_object_object_add(history_item_obj, "http_server_type", json_object_new_string(it->host_info.http_server_type.c_str()));
                }
                if (!it->host_info.referer.empty())
                {
                    json_object_object_add(history_item_obj, "referer", json_object_new_string(it->host_info.referer.c_str()));
                }

                std::string encrypted_password;
                if (!it->host_info.password.empty())
                {
                    Encrypt(it->host_info.password, encrypted_password);
                }

                json_object_object_add(history_item_obj, "username", json_object_new_string(it->host_info.username.c_str()));
                json_object_object_add(history_item_obj, "password", json_object_new_string(encrypted_password.c_str()));
                json_object_object_add(history_item_obj, "src_path", json_object_new_string(it->src_path.c_str()));
                json_object_object_add(history_item_obj, "dest_path", json_object_new_string(it->dest_path.c_str()));
                json_object_object_add(history_item_obj, "file_size", json_object_new_uint64(it->file_size));
                json_object_object_add(history_item_obj, "bytes_transfered", json_object_new_uint64(it->bytes_transfered));
                json_object_object_add(history_item_obj, "state", json_object_new_int(it->state));
                json_object_object_add(history_item_obj, "id", json_object_new_uint64(it->id));
                json_object_object_add(history_item_obj, "timestamp", json_object_new_uint64(it->timestamp));
                json_object_object_add(history_item_obj, "failed_attempts", json_object_new_int(it->failed_attempts));
                json_object_object_add(history_item_obj, "retries", json_object_new_int(it->retries));
                json_object_object_add(history_item_obj, "num_of_threads", json_object_new_int(it->num_of_threads));

                json_object_array_add(history_list, history_item_obj);
            }
        }
        
        json_object_to_file(BG_DOWNLOAD_HISTORY_PATH, history_list);
    }
}
