# Hermes-KMS compositor support: architecture-dependent, so it is packaged
# separately from the noarch DKMS source and seat broker in hermes-kms.spec.
# Built with the same source tarball from the exact release commit.
Name:           hermes-kms-compositor
Version:        0.4.1
Release:        1%{?dist}
Summary:        KWin support for Hermes-KMS virtual displays
License:        MIT
URL:            https://github.com/Open-Pantheon/Hermes-KMS
Source0:        Hermes-KMS-%{version}.tar.gz

BuildRequires:  make
BuildRequires:  gcc
BuildRequires:  pkgconfig(libdrm)
BuildRequires:  pkgconfig(gbm)
Requires:       hermes-kms-dkms = %{version}
Suggests:       kwin-wayland

%description
A preload library that pairs Hermes-KMS cards with the real GPU inside KWin,
so KWin renders on the GPU and scans out on the card without a per-frame CPU
copy, 10-bit and HDR included, plus hermes-kms-kwin, which starts stock KWin
on a Hermes-KMS card with it. Not needed for Gamescope.

%prep
%autosetup -n Hermes-KMS
bash scripts/check-release-version.sh v%{version}

%build
# The Makefile takes CFLAGS and LDFLAGS from the environment %%build exports.
%make_build gpu-pair

%check
make check-gpu-pair check-kwin-helper

%install
make DESTDIR=%{buildroot} install-compositor

%files
%license LICENSES/MIT.txt
%doc docs/compositors.md
/usr/lib/hermes-kms/libhermes-kms-gpu-pair.so
/usr/lib/hermes-kms/hermes-kms-kwin
%dir /usr/lib/systemd/user/plasma-kwin_wayland.service.d
/usr/lib/systemd/user/plasma-kwin_wayland.service.d/hermes-kms.conf

%changelog
* Tue Dec 01 2026 Hermes-KMS contributors - 0.4.1-1
- Compositor support package: GPU pairing preload and hermes-kms-kwin.
