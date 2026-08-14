.PATH:	${SRCTOP}/sys/dev/acpica

KMOD=	acpi_cppc
SRCS=	acpi_cppc.c acpi_pcc.c
SRCS+=	opt_acpi.h acpi_if.h bus_if.h cpufreq_if.h device_if.h

.include <bsd.kmod.mk>
