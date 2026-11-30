# Howdy PAM module

## Requirements

This module depends on `INIReader` and `libevdev`.
They can be installed with these packages:

```
Arch Linux - libinih libevdev
Debian     - libinih-dev libevdev-dev
Fedora     - inih-devel libevdev-devel
OpenSUSE   - inih libevdev-devel
```

If your distribution doesn't provide `INIReader`,
it will be automatically pulled from git at the subproject's pinned version.

## Build

``` sh
meson setup build
ninja -C build # or meson compile -C build
```

## Install

``` sh
meson install -C build
```

Add the following line to your PAM configuration (/etc/pam.d/your-service):

``` pam
auth  sufficient  pam_howdy.so
```

Put Howdy after mandatory login checks and before password authentication in
the specific local PAM service. Keep password authentication and existing
account restrictions in place. Test changes in a separate session before
closing an existing administrative session. Leave `workaround = off` unless
your greeter needs a concurrent password prompt.

`[core] worker_timeout` defaults to 15 seconds and covers interpreter startup,
model loading and camera capture. A missing dependency, failed match or killed
worker is not a match; failures are logged without sending a PAM error message
to the greeter. The PAM stack decides whether to try the password next.

Howdy still uses a Python matcher and distro packages for its native
dependencies. This protects the password path, not the matcher from all
dependency upgrades. A generic webcam or IR camera is not equivalent to a
hardware-backed biometric authenticator with a trusted sensor path. Do not use
Howdy alone where hardware-backed MFA or validated recognition and
presentation-attack detection are required.
