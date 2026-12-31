# SPDX-License-Identifier: GPL-2.0-only
include Makefile

.PHONY: srpm
srpm: rpm-sources
	rpmbuild -bs --define "_topdir $(RPM_TOPDIR)" \
		--define "_srcrpmdir $(outdir)" "$(RPM_SPEC)"
