#include "httplib.h"
#include <iostream>

int main() {
    std::cout << "Testing httplib on Windows..." << std::endl;
    
    httplib::Server svr;
    
    svr.Get("/", [](const httplib::Request&, httplib::Response& res) {
        res.set_content("Hello World!", "text/plain");
    });
    
    std::cout << "Starting server on port 8081..." << std::endl;
    bool success = svr.listen("0.0.0.0", 8081);
    
    if (success) {
        std::cout << "Server started successfully!" << std::endl;
    } else {
        std::cout << "Failed to start server!" << std::endl;
    }
    
    return 0;
}
