#pragma once
// wsmd's /api/config/* (docs/wsmfile.md). An apply calls wsmd's own endpoints, and wsmd answers one request at a time,
// so these requests are answered on a thread of their own: take() owns the socket from then on.
#include <winsock2.h>

#include <string>

namespace wsm::runtime::wsmfile_service {

// Returns false (and leaves the socket alone) for paths outside /api/config/.
bool take(SOCKET client, const std::string& request, const std::string& method, const std::string& path, const std::string& wsm_root);

}  // namespace wsm::runtime::wsmfile_service
