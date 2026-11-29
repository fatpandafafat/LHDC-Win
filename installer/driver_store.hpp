#pragma once
namespace lhdc {
// Windows keeps the driver package that used a service last, and marks it for
// reconfiguration when a newer package of the same project changes the image
// path of that service. The reconfiguration only runs at the next boot: it
// removes the service key and leaves the service name occupied in the service
// control manager, so the next install fails in the INF Add Service step with
// ERROR_FILE_NOT_FOUND and cannot be repaired without another boot.
// Removing the superseded packages of this project before the install keeps a
// single package per service, which avoids the reconfiguration entirely.
// Only packages that declare the given service are removed, and the package
// that is being installed is kept. Returns the number of removed packages.
int remove_superseded_packages(const wchar_t* service,const wchar_t* keep_inf_name);
}
