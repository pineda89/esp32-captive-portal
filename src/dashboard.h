#pragma once

#include <WebServer.h>

void startDashboard(WebServer& web);
bool isAuthenticated(IPAddress peer);
bool recordLogin(IPAddress peer, const String& user, bool valid);
