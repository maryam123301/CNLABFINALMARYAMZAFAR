#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <filesystem>
#include <algorithm>
#include <cctype>
#include <cstring>

#ifdef _WIN32
    #define WIN32_LEAN_AND_MEAN
    #include <winsock2.h>
    #include <ws2tcpip.h>
    using socket_t = SOCKET;
    const socket_t BAD_SOCKET = INVALID_SOCKET;
    void closeSocket(socket_t s) { closesocket(s); }
#else
    #include <sys/types.h>
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    #include <signal.h>
    using socket_t = int;
    const socket_t BAD_SOCKET = -1;
    void closeSocket(socket_t s) { close(s); }
#endif

using namespace std;
namespace fs = std::filesystem;

string studentID;
mutex logMutex;

bool sendAll(socket_t client, const char* data, size_t length)
{
    size_t sent = 0;

    while (sent < length)
    {
        size_t remaining = length - sent;
        int amount = static_cast<int>(
            min(remaining, static_cast<size_t>(1024 * 1024))
        );

        int n = send(client, data + sent, amount, 0);

        if (n <= 0)
            return false;

        sent += n;
    }

    return true;
}

bool sendAll(socket_t client, const string& data)
{
    return sendAll(client, data.data(), data.size());
}

string getContentType(const fs::path& file)
{
    string ext = file.extension().string();

    transform(ext.begin(), ext.end(), ext.begin(),
        [](unsigned char c) { return static_cast<char>(tolower(c)); });

    if (ext == ".html")
        return "text/html";

    if (ext == ".txt")
        return "text/plain";

    return "application/octet-stream";
}

void sendResponse(
    socket_t client,
    const string& status,
    const string& contentType,
    const string& body)
{
    string header =
        "HTTP/1.1 " + status + "\r\n" +
        "Content-Type: " + contentType + "\r\n" +
        "Content-Length: " + to_string(body.size()) + "\r\n" +
        "Connection: close\r\n" +
        "X-Student-ID: " + studentID + "\r\n" +
        "\r\n";

    sendAll(client, header);
    sendAll(client, body);
}

void sendError(socket_t client, const string& status,
               const string& message)
{
    string body =
        "<!DOCTYPE html>\n"
        "<html><head><title>" + status +
        "</title></head><body><h1>" + status +
        "</h1><p>" + message +
        "</p></body></html>\n";

    sendResponse(client, status, "text/html", body);
}

bool isInsideRoot(const fs::path& root, const fs::path& file)
{
    auto r = root.begin();
    auto f = file.begin();

    for (; r != root.end(); ++r, ++f)
    {
        if (f == file.end() || *r != *f)
            return false;
    }

    return true;
}

string decodePath(string path)
{
    string result;

    for (size_t i = 0; i < path.size(); i++)
    {
        if (path[i] == '%' && i + 2 < path.size())
        {
            try
            {
                int value = stoi(path.substr(i + 1, 2), nullptr, 16);
                result += static_cast<char>(value);
                i += 2;
            }
            catch (...)
            {
                result += path[i];
            }
        }
        else
        {
            result += path[i];
        }
    }

    return result;
}

void handleClient(socket_t client, sockaddr_in address, fs::path root)
{
    string request;
    char buffer[4096];
    bool complete = false;

    // Read until the HTTP header-ending blank line.
    while (request.find("\r\n\r\n") == string::npos)
    {
        int n = recv(client, buffer, sizeof(buffer), 0);

        if (n <= 0)
            break;

        request.append(buffer, n);

        if (request.size() > 65536)
            break;
    }

    size_t lineEnd = request.find("\r\n");

    string requestLine =
        (lineEnd == string::npos)
        ? request
        : request.substr(0, lineEnd);

    char ip[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &address.sin_addr, ip, sizeof(ip));

    {
        lock_guard<mutex> lock(logMutex);

        cout << ip << ":"
             << ntohs(address.sin_port)
             << " " << requestLine << endl;
    }

    if (request.find("\r\n\r\n") == string::npos ||
        lineEnd == string::npos)
    {
        sendError(client, "400 Bad Request",
                  "Incomplete HTTP request.");
        closeSocket(client);
        return;
    }

    // Split the request line into exactly three parts.
    istringstream input(requestLine);

    string method, path, version, extra;

    input >> method >> path >> version;

    if (method.empty() || path.empty() || version.empty() ||
        (input >> extra) ||
        version.rfind("HTTP/", 0) != 0)
    {
        sendError(client, "400 Bad Request",
                  "Invalid HTTP request line.");
        closeSocket(client);
        return;
    }

    // Only GET is supported.
    if (method != "GET")
    {
        sendError(client, "501 Not Implemented",
                  "Only GET requests are supported.");
        closeSocket(client);
        return;
    }

    // Remove query string.
    size_t query = path.find('?');

    if (query != string::npos)
        path = path.substr(0, query);

    path = decodePath(path);

    if (path.empty() || path[0] != '/' ||
        path.find('\\') != string::npos)
    {
        sendError(client, "400 Bad Request",
                  "Invalid request path.");
        closeSocket(client);
        return;
    }

    // The root URL displays one.html.
    if (path == "/")
        path = "/one.html";

    fs::path relativePath = path.substr(1);

    // Prevent directory traversal.
    for (const auto& part : relativePath)
    {
        if (part == ".." || part == ".")
        {
            sendError(client, "404 Not Found",
                      "File not found.");
            closeSocket(client);
            return;
        }
    }

    fs::path filePath = root / relativePath;

    error_code ec;

    fs::path actualPath = fs::weakly_canonical(filePath, ec);

    if (ec || !isInsideRoot(root, actualPath) ||
        !fs::exists(actualPath) ||
        !fs::is_regular_file(actualPath))
    {
        sendError(client, "404 Not Found",
                  "The requested file does not exist.");
        closeSocket(client);
        return;
    }

    // Open the file in binary mode.
    ifstream file(actualPath, ios::binary | ios::ate);

    if (!file)
    {
        sendError(client, "404 Not Found",
                  "Unable to open requested file.");
        closeSocket(client);
        return;
    }

    streamsize fileSize = file.tellg();
    file.seekg(0, ios::beg);

    string contentType = getContentType(actualPath);

    string header =
        "HTTP/1.1 200 OK\r\n" +
        string("Content-Type: ") + contentType + "\r\n" +
        "Content-Length: " + to_string(fileSize) + "\r\n" +
        "Connection: close\r\n" +
        "X-Student-ID: " + studentID + "\r\n" +
        "\r\n";

    if (!sendAll(client, header))
    {
        closeSocket(client);
        return;
    }

    // Send the complete file, even if send() sends only part.
    char fileBuffer[8192];

    while (file)
    {
        file.read(fileBuffer, sizeof(fileBuffer));
        streamsize bytesRead = file.gcount();

        if (bytesRead > 0)
        {
            if (!sendAll(client, fileBuffer,
                         static_cast<size_t>(bytesRead)))
            {
                break;
            }
        }
    }

    file.close();
    closeSocket(client);
}

int main(int argc, char* argv[])
{
    if (argc != 3)
    {
        cout << "Usage: ./server <port> <document_root>\n";
        return 1;
    }

    int port = 0;

    try
    {
        port = stoi(argv[1]);
    }
    catch (...)
    {
        cout << "Invalid port number.\n";
        return 1;
    }

    if (port < 1 || port > 65535)
    {
        cout << "Port must be between 1 and 65535.\n";
        return 1;
    }

    fs::path root;

    try
    {
        root = fs::canonical(argv[2]);
    }
    catch (...)
    {
        cout << "Document root does not exist.\n";
        return 1;
    }

    if (!fs::is_directory(root))
    {
        cout << "Document root must be a directory.\n";
        return 1;
    }

    cout << "Enter your full registration number: ";
    getline(cin, studentID);

    if (studentID.empty())
    {
        cout << "Registration number is required.\n";
        return 1;
    }

#ifdef _WIN32
    WSADATA wsa;

    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        cout << "Winsock initialization failed.\n";
        return 1;
    }
#else
    signal(SIGPIPE, SIG_IGN);
#endif

    socket_t serverSocket =
        socket(AF_INET, SOCK_STREAM, 0);

    if (serverSocket == BAD_SOCKET)
    {
        cout << "Socket creation failed.\n";
        return 1;
    }

    int reuse = 1;

#ifdef _WIN32
    setsockopt(serverSocket, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&reuse),
               sizeof(reuse));
#else
    setsockopt(serverSocket, SOL_SOCKET, SO_REUSEADDR,
               &reuse, sizeof(reuse));
#endif

    sockaddr_in serverAddress{};

    serverAddress.sin_family = AF_INET;
    serverAddress.sin_addr.s_addr = htonl(INADDR_ANY);
    serverAddress.sin_port = htons(port);

    if (bind(serverSocket,
             reinterpret_cast<sockaddr*>(&serverAddress),
             sizeof(serverAddress)) < 0)
    {
        cout << "Bind failed. Port may already be in use.\n";
        closeSocket(serverSocket);
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }

    if (listen(serverSocket, 10) < 0)
    {
        cout << "Listen failed.\n";
        closeSocket(serverSocket);
#ifdef _WIN32
        WSACleanup();
#endif
        return 1;
    }

    cout << "\nHTTP server started successfully.\n";
    cout << "Port: " << port << endl;
    cout << "Document root: " << root.string() << endl;
    cout << "Open: http://localhost:" << port << "/\n";
    cout << "Press Ctrl+C to stop the server.\n\n";

    while (true)
    {
        sockaddr_in clientAddress{};

#ifdef _WIN32
        int addressLength = sizeof(clientAddress);
#else
        socklen_t addressLength = sizeof(clientAddress);
#endif

        socket_t clientSocket =
            accept(serverSocket,
                   reinterpret_cast<sockaddr*>(&clientAddress),
                   &addressLength);

        if (clientSocket == BAD_SOCKET)
            continue;

        // One independent thread for each connection.
        thread(handleClient, clientSocket,
               clientAddress, root).detach();
    }

    closeSocket(serverSocket);

#ifdef _WIN32
    WSACleanup();
#endif

    return 0;
}
