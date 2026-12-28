#pragma once

#include "duckdb/main/client_context.hpp"
#include "duckdb/common/allocator.hpp"
#include "duckdb/main/connection_manager.hpp"
#include "duckdb/main/connection.hpp"
#include "execution_request.hpp"
#include "file_operation_request.hpp"
#include "files.hpp"
#include "http_error_data.hpp"
#include "large_stack_thread_pool.hpp"
#include "result.hpp"
#include "setup.hpp"
#include "table_functions_bind_data.hpp"
#include "uri.hpp"
#include "write_file_request.hpp"

#define CPPHTTPLIB_OPENSSL_SUPPORT
#include "httplib.hpp"

#include <duckdb/common/types/blob.hpp>
#include <mutex>

namespace duckdb {
using namespace duckdb_httplib_openssl; // NOLINT(*-build-using-namespace)
using namespace duckdb_yyjson;          // NOLINT(*-build-using-namespace)
#include <string>

static bool tryCommand(const std::string& command, const std::string& argument) {
	// Ensure argument does not contain unsafe characters
	if (argument.find('"') != std::string::npos || argument.find(';') != std::string::npos ||
		argument.find('|') != std::string::npos) {
		return false; // Prevent command injection
	    }

	// Construct the command safely
	const std::string safeCommand = command + " \"" + argument + "\"";
	// system(...) returns -1 on error; return code depends on shell command success
	return (std::system(safeCommand.c_str()) == 0);
}

static void openURL(const std::string& url) {
	// Try xdg-open first
	if (tryCommand("xdg-open", url)) {
		return;
	}
	// Try open (macOS)
	if (tryCommand("open", url)) {
		return;
	}
	// Finally try start (Windows)
	// The 2> redirection won't work on Windows cmd, but won't break either
	tryCommand("start", url + " 2> nul");
}

class DashHttpServer {
public:
	DashHttpServer() {
		// Statics are destroyed in reverse order: the allocator must outlive the TEMP tables of the session connection.
		Allocator::DefaultAllocator();
		server.new_task_queue = [] { return new LargeStackThreadPool(CPPHTTPLIB_THREAD_POOL_COUNT); };
		server.set_pre_routing_handler([this](const Request &req, Response &res) {
			return RefuseForeignHost(req, res) ? Server::HandlerResponse::Handled : Server::HandlerResponse::Unhandled;
		});
		Post("/api/query", [this](const Request &req, Response &res) { ExecuteQuery(req, res); });
		Post("/api/cancel", [this](const Request &req, Response &res) { CancelAllQueries(req, res); });
		Post("/api/fs/read",
		     [this](const Request &req, Response &res) { RunFileOperation(FileOperation::READ, req, res); });
		Post("/api/fs/write", [this](const Request &req, Response &res) { WriteFile(req, res); });
		Post("/api/fs/move",
		     [this](const Request &req, Response &res) { RunFileOperation(FileOperation::MOVE, req, res); });
		Post("/api/fs/remove",
		     [this](const Request &req, Response &res) { RunFileOperation(FileOperation::REMOVE, req, res); });
		Post("/api/fs/mkdir",
		     [this](const Request &req, Response &res) { RunFileOperation(FileOperation::MKDIR, req, res); });
		server.Get("/api/ping", [](const Request &, Response &res) { res.body = "pong"; });
		server.Get("/api/dash-dir", [this](const Request &req, Response &res) { ServeDashDirectory(req, res); });
		server.Get("/api/fs/cwd", [this](const Request &, Response &res) {
			AddCorsHeaders(res);
			res.set_content(FileSystem::GetWorkingDirectory(), "text/plain");
		});
		server.Get(".*", [this](const Request &req, Response &res) { ServeUi(req, res); });
		server.Options(".*", [this](const Request &, Response &res) { AddCorsHeaders(res); });
	}
	~DashHttpServer() {
		Stop();
	}

	void XorEncrypt(std::vector<uint8_t>& data, const std::vector<uint8_t>& key) {
		D_ASSERT(!key.empty());
		for (size_t i = 0; i < data.size(); i++) {
			data[i] ^= key[i % key.size()];
		}
	}

	std::string XorEncrypt(const std::string& data, const std::string& key) {
		std::vector<uint8_t> data_vec(data.begin(), data.end());
		std::vector<uint8_t> key_vec(key.begin(), key.end());
		XorEncrypt(data_vec, key_vec);
		return std::string(data_vec.begin(), data_vec.end());
	}

	void Start(ClientContext &c, const StartServerFunctionData &data) {
		if (started.exchange(true)) {
			throw ExecutorException("Server already started");
		}

		std::string base_url = "http://" +  data.host + ":" + std::to_string(data.port);
		std::string user_click_url = base_url;
		// say that the client should use the duckdbhttp API
		// without specifying the url parameter, the client will use the same URL as the server
		user_click_url += "/?api=http";
		// add the API key if it is set
		if (!data.api_key.empty()) {
			auto encryption_key = "DuckDB"; // this should not be secure, but just obfuscate the key
			auto encrypted_api_key = XorEncrypt(data.api_key, encryption_key);
			user_click_url += "&k=" + StringUtil::URLEncode(encrypted_api_key);
		}
		if (data.open_browser) {
			openURL(user_click_url);
		}
		Printer::Print("Starting server on " + user_click_url);

		db_instance = c.db;
		// One connection for the life of the server, so USE, SET and TEMP objects persist
		// across requests instead of dying with the connection that created them.
		session_connection = make_uniq<Connection>(*c.db);

		api_key = data.api_key;
		enable_cors = data.enable_cors;
		ui_proxy = data.ui_proxy;
		loopback_only = IsLoopback(data.host) && !enable_cors && api_key.empty();

		const auto host = data.host;
		const auto port = data.port;
		listen_failed = false;
		server_thread = std::thread([host, port, this] { listen_failed = !server.listen(host, port); });

		// Return only once the socket accepts connections, so a caller that fires a request straight
		// after start_dash does not race the listen thread.
		while (!server.is_running() && !listen_failed) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		if (listen_failed) {
			server_thread.join();
			session_connection.reset();
			db_instance.reset();
			started = false;
			throw IOException("Failed to start HTTP server on " + host + ":" + std::to_string(port));
		}
	}

	void Stop(const bool join_thread = true) {
		if (!started.exchange(false)) {
			return;
		}

		Printer::Print("Stopping server");
		server.stop();
		{
			std::lock_guard<std::mutex> guard(session_mutex);
			session_connection.reset();
		}
		db_instance.reset();
		if (join_thread) {
			server_thread.join();
		} else {
			server_thread.detach();
		}
	}

private:
	void Post(const std::string &path, Server::Handler handler) {
		server.Post(path, [this, handler](const Request &req, Response &res) {
			if (!enable_cors && IsCrossSite(req)) {
				RespondError(HttpErrorData {Forbidden_403, "Requests from other sites need enable_cors"}, res);
				return;
			}
			handler(req, res);
		});
	}

	static bool IsLoopback(const std::string &host) {
		return host == "localhost" || host == "127.0.0.1" || host == "::1" || host == "[::1]";
	}

	//! The Host header without its port.
	static std::string HostName(const std::string &host) {
		const auto port_start = host.rfind(':');
		const bool has_port = port_start != std::string::npos && host.back() != ']';
		return has_port ? host.substr(0, port_start) : host;
	}

	//! Browsers send the page's origin along with every POST. Without CORS headers a page of another site cannot read
	//! the response, but its request would still run.
	static bool IsCrossSite(const Request &req) {
		if (!req.has_header("Origin")) {
			return false;
		}
		const auto origin = req.get_header_value("Origin");
		const auto scheme_end = origin.find("://");
		return scheme_end == std::string::npos || origin.substr(scheme_end + 3) != req.get_header_value("Host");
	}

	void ExecuteQuery(const Request &req, Response &res) {
		AddCorsHeaders(res);
		auto execution_request = ExecutionRequest::FromRequest(req, api_key);
		RETURN_IF_ERROR_CB(execution_request, ([&res](const HttpErrorData &error) { RespondError(error, res); }))

		// Requests share one ClientContext, which runs a single query at a time.
		std::lock_guard<std::mutex> guard(session_mutex);
		if (!session_connection) {
			RespondError(HttpErrorData {InternalServerError_500, "Database not available"}, res);
			return;
		}
		auto execution_error = execution_request->Execute(*session_connection, res);
		RETURN_IF_ERROR_CB(execution_error, ([&res](const HttpErrorData &error) { RespondError(error, res); }));
	}

	void WriteFile(const Request &req, Response &res) const {
		AddCorsHeaders(res);

		auto write_file_request = WriteFileRequest::FromRequest(req, api_key);
		RETURN_IF_ERROR_CB(write_file_request, ([&res](const HttpErrorData &error) { RespondError(error, res); }));

		auto db = db_instance.lock();
		if (!db) {
			RespondError(HttpErrorData {InternalServerError_500, "Database not available"}, res);
			return;
		}

		auto write_error = write_file_request->Execute(db, res);
		RETURN_IF_ERROR_CB(write_error, ([&res](const HttpErrorData &error) { RespondError(error, res); }));
	}

	void RunFileOperation(const FileOperation operation, const Request &req, Response &res) const {
		AddCorsHeaders(res);

		auto request = FileOperationRequest::FromRequest(operation, req, api_key);
		RETURN_IF_ERROR_CB(request, ([&res](const HttpErrorData &error) { RespondError(error, res); }));

		auto db = db_instance.lock();
		if (!db) {
			RespondError(HttpErrorData {InternalServerError_500, "Database not available"}, res);
			return;
		}

		auto operation_error = request->Execute(db, res);
		RETURN_IF_ERROR_CB(operation_error, ([&res](const HttpErrorData &error) { RespondError(error, res); }));
	}

	// DNS rebinding: a website can point its own domain at this server, but its requests still name that domain.
	bool RefuseForeignHost(const Request &req, Response &res) const {
		if (!loopback_only || IsLoopback(HostName(req.get_header_value("Host")))) {
			return false;
		}
		RespondError(HttpErrorData {Forbidden_403, "Requests for other host names need enable_cors or an api_key"},
		             res);
		return true;
	}

	void CancelAllQueries(const Request &req, Response &res) const {
		AddCorsHeaders(res);

		auto result = HasCorrectApiKey(api_key, req);
		RETURN_IF_ERROR_CB(result, ([&res](const HttpErrorData &error) { RespondError(error, res); }));

		auto db = db_instance.lock();
		if (!db) {
			res.status = 500;
			res.set_content("{\"error\": \"Database not available\"}", "application/json");
			return;
		}

		// Get all active connections and interrupt them
		auto &connection_manager = ConnectionManager::Get(*db);
		auto connections = connection_manager.GetConnectionList();

		idx_t cancelled_count = 0;
		for (auto &context : connections) {
			if (context) {
				context->Interrupt();
				cancelled_count++;
			}
		}

		// Return success response with count
		res.status = 200;
		res.set_content("{\"cancelled\": " + std::to_string(cancelled_count) + "}", "application/json");
	}

	void ServeDashDirectory(const Request &, Response &res) const {
		AddCorsHeaders(res);

		auto db = db_instance.lock();
		if (!db) {
			res.status = 500;
			res.set_content("Database not available", "text/plain");
			return;
		}

		auto dash_dir = GetDashDirectory(db->GetFileSystem());
		if (dash_dir.empty()) {
			res.status = 500;
			res.set_content("Could not resolve dash directory", "text/plain");
			return;
		}

		res.status = 200;
		res.set_content(dash_dir, "text/plain");
	}

	void ServeUi(const Request &req, Response &res) const {
		if (ui_proxy.Valid()) {
			ServerFromProxy(req, res);
		} else {
			ServerFromLocal(req, res);
		}
	}

	vector<Byte> Base64Decode(const string &key) const {
		auto result_size = Blob::FromBase64Size(key);
		auto output = duckdb::unique_ptr<unsigned char[]>(new unsigned char[result_size]);
		Blob::FromBase64(key, output.get(), result_size);
		return vector<uint8_t>(output.get(), output.get() + result_size);
	}


	void ServerFromLocal(const Request &req, Response &res) const {
		auto file = GetFile(req.path);
		if (!file && StringUtil::StartsWith(req.path, "/projects")) {
			// The UI routes these paths itself, so a reload or a bookmark needs its page.
			file = GetFile("/");
		}
		if (!file) {
			res.status = 404;
			res.set_content("Not found", "text/plain");
			return;
		}

		auto string_content = std::string(file->content, file->content_length);
		auto result_size = Blob::FromBase64Size(string_content);
		vector<Byte> decoded = Base64Decode(file->content);
		unsigned char *decoded_ptr = decoded.data();
		// create a string from decoded bytes
		std::string decoded_str(reinterpret_cast<char *>(decoded_ptr), result_size);

		// get the content as bytes
		res.set_content(decoded_str, file->content_type);
	}

	void ServerFromProxy(const Request &req, Response &res) const {
		Client cli(ui_proxy.HostWithProtocol());
		string path;
		if (StringUtil::StartsWith(req.path, ui_proxy.Path)) {
			path = req.path;
		} else {
			path = ui_proxy.Path + req.path;
		}
		auto response = cli.Get(path);

		if (!response) {
			res.status = 500;
			res.set_content(to_string(response.error()), "text/plain");
			return;
		}

		res.set_content(response->body.c_str(), response->body.size(), response->get_header_value("Content-Type"));
		res.status = response->status;
	}

	static void RespondError(HttpErrorData error, Response &res) {
		error.ConvertErrorToJSON();
		res.status = error.status_code;
		res.set_content(error.Message(), "application/json");
	}

	void AddCorsHeaders(Response &res) const {
		if (!enable_cors) {
			return;
		}
		res.set_header("Access-Control-Allow-Origin", "*");
		res.set_header("Access-Control-Allow-Methods", "POST, GET, OPTIONS");
		res.set_header("Access-Control-Allow-Headers", "X-Api-Key, Content-Type");
		res.set_header("Access-Control-Allow-Credentials", "true");
		res.set_header("Access-Control-Max-Age", "86400");
	}

	std::atomic_bool started {false};
	std::atomic_bool listen_failed {false};
	Server server;

	string api_key {};
	Uri ui_proxy {};
	bool enable_cors = false;
	//! Refuse other host names: a site can point its own name at 127.0.0.1 (DNS rebinding) and pass IsCrossSite.
	bool loopback_only = false;

	std::thread server_thread;
	weak_ptr<DatabaseInstance> db_instance;
	unique_ptr<Connection> session_connection;
	std::mutex session_mutex;
};

DashHttpServer server;

inline DashHttpServer &GetServer(ClientContext &) {
	return server;
}

} // namespace duckdb
