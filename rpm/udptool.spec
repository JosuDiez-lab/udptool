Name: udptool
Summary: Minimal UDP send and receive test tool
Version: 1.2.0
Release: 1
Group: Applications
License: BSD-3-Clause
Source0: %{name}-%{version}.tar.gz
%global debug_package %{nil}
BuildRequires: pkgconfig(Qt5Core)
BuildRequires: pkgconfig(Qt5Network)
%description
Minimal UDP send and receive test tool: unicast listen and send, plus
multicast join and send, for the TFG emulator test bench.
%prep
%setup -q
%build
qmake
make %{?_smp_mflags}
%install
rm -rf %{buildroot}
make INSTALL_ROOT=%{buildroot} install
%files
%{_bindir}/udptool

%changelog
* Sat Dec 12 2026 Josu Diez <jdiez073@ikasle.ehu.eus> - 1.2.0-1
- Apply the independent review (U-1 to U-10): <if-ip> is required for
  join and msend; msend binds to <if-ip> and checks the TTL and the
  interface it gets; stricter argument checks; received payloads shown
  with their size, in hex when not printable; errors go to stderr;
  no 500 ms wait after a send; the spec is tracked in git.
* Sat Dec 12 2026 Josu Diez <jdiez073@ikasle.ehu.eus> - 1.1.0-1
- Add join and msend for the multicast test bench.
* Mon Oct 19 2026 Josu Diez <jdiez073@ikasle.ehu.eus> - 1.0.0-3
- listen and send, verified between the host and the emulator.
