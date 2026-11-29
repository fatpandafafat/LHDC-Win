#pragma once
#include <filesystem>
namespace lhdc {
// A driver store package keeps the binary it was published with. When the
// package is republished with an unchanged INF, Windows reuses the published
// folder and the previous driver image stays in place, so a rebuilt driver is
// silently not installed. This compares the driver image the system loaded
// with the payload that was staged and refuses to continue when they differ.
void verify_driver_payload(const std::filesystem::path& staged_sys,const wchar_t* service);
// Windows keeps a driver service only as long as a driver package uses it.
// Replacing the package, or handing the device back to the inbox driver, can
// remove the service key, and the next install then fails in the INF's
// Add Service step with ERROR_FILE_NOT_FOUND because setupapi only updates an
// existing service. This registers the service before the install so that
// setupapi finds it and updates it again.
void ensure_kernel_service(const wchar_t* service,const wchar_t* display,const std::filesystem::path& image);
}
