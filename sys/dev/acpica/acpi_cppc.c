/*-
 * Copyright (c) 2026 Olivier Houchard
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * Support for Collaborative Processor Performance Control (CPPC) as
 * described by the _CPC object, ACPI spec section 8.4.6.1.  System
 * Memory addressed registers are supported, i.e. platforms where the
 * desired performance level is written to a shared memory mailbox
 * polled by the power management firmware, as well as PCC channels
 * (in polled mode, through acpi_pcc.c).  Functional Fixed Hardware
 * registers are not supported; on x86 the native drivers (est,
 * hwpstate, hwpstate_intel) serve that hardware.
 *
 * The registers are mapped with bus_space_map() on the parent bus
 * tag rather than allocated as bus resources: the mailboxes commonly
 * live in regions the firmware also declares reserved, which makes
 * them unavailable from the resource managers, and on some platforms
 * (e.g. the CIX CD8180) the surrounding region is firewalled so that
 * only the advertised words may be touched; a device-attribute
 * mapping restricted to the register is required either way.
 */

#include <sys/cdefs.h>
#include "opt_acpi.h"
#include <sys/param.h>
#include <sys/kernel.h>
#include <sys/bus.h>
#include <sys/cpu.h>
#include <sys/module.h>

#include <machine/bus.h>

#include <contrib/dev/acpica/include/acpi.h>

#include <dev/acpica/acpivar.h>
#include <dev/acpica/acpi_pcc.h>

#include "cpufreq_if.h"

#define	_COMPONENT	ACPI_PROCESSOR
ACPI_MODULE_NAME("CPPC")

#define	CPPC_NUM_ENTRIES	0
#define	CPPC_REVISION		1
#define	CPPC_HIGHEST_PERF	2
#define	CPPC_NOMINAL_PERF	3
#define	CPPC_LOWEST_NONLIN_PERF	4
#define	CPPC_LOWEST_PERF	5
#define	CPPC_GUARANTEED_REG	6
#define	CPPC_DESIRED_REG	7
#define	CPPC_ENABLE_REG		16
#define	CPPC_REFERENCE_PERF	20
#define	CPPC_LOWEST_FREQ	21
#define	CPPC_NOMINAL_FREQ	22

/* NumEntries counts the whole package, itself and the revision included. */
#define	CPPC_COUNT_MIN		2

/* Levels exposed through the cpufreq(4) framework. */
#define	CPPC_MAX_LEVELS		16

/* Commands of the CPPC protocol over PCC, ACPI spec 8.4.7.1.5. */
#define	CPPC_PCC_CMD_READ	0x00
#define	CPPC_PCC_CMD_WRITE	0x01

struct acpi_cppc_softc {
	device_t	 dev;
	ACPI_HANDLE	 handle;
	bus_space_tag_t	 bst;
	bus_space_handle_t desired_bsh; /* Desired performance mailbox... */
	struct acpi_pcc_channel *pcc;	/* ...or its PCC channel... */
	uint64_t	 pcc_desired_off; /* ...and offset therein. */
	uint32_t	 pcc_last_perf;
	int		 desired_width;	/* GAS RegisterBitWidth. */
	uint32_t	 highest_perf;
	uint32_t	 nominal_perf;
	uint32_t	 lowest_perf;
	uint32_t	 nominal_mhz;	/* 0 if firmware gave no frequency. */
};

static void	acpi_cppc_identify(driver_t *driver, device_t parent);
static int	acpi_cppc_probe(device_t dev);
static int	acpi_cppc_attach(device_t dev);
static int	acpi_cppc_detach(device_t dev);
static int	acpi_cppc_settings(device_t dev, struct cf_setting *sets,
		    int *count);
static int	acpi_cppc_set(device_t dev, const struct cf_setting *set);
static int	acpi_cppc_get(device_t dev, struct cf_setting *set);
static int	acpi_cppc_type(device_t dev, int *type);

static device_method_t acpi_cppc_methods[] = {
	/* Device interface */
	DEVMETHOD(device_identify,	acpi_cppc_identify),
	DEVMETHOD(device_probe,		acpi_cppc_probe),
	DEVMETHOD(device_attach,	acpi_cppc_attach),
	DEVMETHOD(device_detach,	acpi_cppc_detach),

	/* cpufreq interface */
	DEVMETHOD(cpufreq_drv_set,	acpi_cppc_set),
	DEVMETHOD(cpufreq_drv_get,	acpi_cppc_get),
	DEVMETHOD(cpufreq_drv_type,	acpi_cppc_type),
	DEVMETHOD(cpufreq_drv_settings,	acpi_cppc_settings),

	DEVMETHOD_END
};

static driver_t acpi_cppc_driver = {
	"acpi_cppc",
	acpi_cppc_methods,
	sizeof(struct acpi_cppc_softc),
};

DRIVER_MODULE(acpi_cppc, cpu, acpi_cppc_driver, 0, 0);
MODULE_DEPEND(acpi_cppc, acpi, 1, 1, 1);

static int
cppc_get_int(ACPI_OBJECT *pkg, u_int idx, uint32_t count, uint32_t *dst)
{
	if (idx >= pkg->Package.Count || idx >= count)
		return (ENOENT);
	if (pkg->Package.Elements[idx].Type != ACPI_TYPE_INTEGER)
		return (EINVAL);
	*dst = (uint32_t)pkg->Package.Elements[idx].Integer.Value;
	return (0);
}

static int
cppc_get_gas(ACPI_OBJECT *pkg, u_int idx, uint32_t count,
    ACPI_GENERIC_ADDRESS *gas)
{
	ACPI_OBJECT *obj;
	ACPI_RESOURCE *res;
	ACPI_STATUS status;

	if (idx >= pkg->Package.Count || idx >= count)
		return (ENOENT);
	obj = &pkg->Package.Elements[idx];
	if (obj->Type != ACPI_TYPE_BUFFER ||
	    obj->Buffer.Length > UINT16_MAX)
		return (EINVAL);
	status = AcpiBufferToResource(obj->Buffer.Pointer,
	    obj->Buffer.Length, &res);
	if (ACPI_FAILURE(status))
		return (EINVAL);
	if (res->Type != ACPI_RESOURCE_TYPE_GENERIC_REGISTER) {
		ACPI_FREE(res);
		return (EINVAL);
	}
	gas->SpaceId = res->Data.GenericReg.SpaceId;
	gas->BitWidth = res->Data.GenericReg.BitWidth;
	gas->BitOffset = res->Data.GenericReg.BitOffset;
	gas->AccessWidth = res->Data.GenericReg.AccessSize;
	gas->Address = res->Data.GenericReg.Address;
	ACPI_FREE(res);
	return (0);
}

/* Map a System Memory GAS register on the parent's bus space tag. */
static int
cppc_map_gas(bus_space_tag_t bst, ACPI_GENERIC_ADDRESS *gas,
    bus_space_handle_t *bsh)
{
	if (gas->SpaceId != ACPI_ADR_SPACE_SYSTEM_MEMORY ||
	    gas->Address == 0 ||
	    (gas->BitWidth != 32 && gas->BitWidth != 64))
		return (EINVAL);
	return (bus_space_map(bst, gas->Address, gas->BitWidth / 8, 0, bsh));
}

static uint32_t
cppc_reg_read(bus_space_tag_t bst, bus_space_handle_t bsh, int width)
{
	if (width == 64)
		return ((uint32_t)bus_space_read_8(bst, bsh, 0));
	return (bus_space_read_4(bst, bsh, 0));
}

static void
cppc_reg_write(bus_space_tag_t bst, bus_space_handle_t bsh, int width,
    uint32_t val)
{
	if (width == 64)
		bus_space_write_8(bst, bsh, 0, val);
	else
		bus_space_write_4(bst, bsh, 0, val);
}

/*
 * For a PCC register, the access size of the GAS holds the subspace ID
 * and its address the offset of the register within the subspace
 * communication space.
 */
static bool
cppc_pcc_attach(struct acpi_cppc_softc *sc, ACPI_GENERIC_ADDRESS *gas)
{
	if (gas->BitWidth != 32 && gas->BitWidth != 64)
		return (false);
	sc->pcc = acpi_pcc_get_channel(gas->AccessWidth);
	if (sc->pcc == NULL)
		return (false);
	sc->pcc_desired_off = gas->Address;
	return (true);
}

/*
 * Fetch a _CPC element that may be either an integer or a register.
 * Registers are read through the PCC channel, refreshing the
 * communication space with a READ command first, or with AcpiRead()
 * for the other supported address spaces.
 */
static int
cppc_get_val(struct acpi_cppc_softc *sc, ACPI_OBJECT *pkg, u_int idx,
    uint32_t count, uint32_t *dst)
{
	ACPI_GENERIC_ADDRESS gas;
	ACPI_STATUS status;
	uint64_t val;
	int error;

	if (cppc_get_int(pkg, idx, count, dst) == 0)
		return (0);
	if (cppc_get_gas(pkg, idx, count, &gas) != 0 || gas.Address == 0)
		return (EINVAL);
	if (gas.SpaceId == ACPI_ADR_SPACE_PLATFORM_COMM) {
		if (sc->pcc == NULL ||
		    sc->pcc != acpi_pcc_get_channel(gas.AccessWidth))
			return (EINVAL);
		acpi_pcc_lock(sc->pcc);
		error = acpi_pcc_cmd(sc->pcc, CPPC_PCC_CMD_READ);
		if (error == 0)
			error = acpi_pcc_read(sc->pcc, gas.Address,
			    gas.BitWidth, &val);
		acpi_pcc_unlock(sc->pcc);
		if (error != 0)
			return (error);
	} else {
		status = AcpiRead(&val, &gas);
		if (ACPI_FAILURE(status))
			return (ENXIO);
	}
	*dst = (uint32_t)val;
	return (0);
}

static void
acpi_cppc_identify(driver_t *driver, device_t parent)
{
	ACPI_HANDLE handle;

	if (device_find_child(parent, "acpi_cppc", DEVICE_UNIT_ANY) != NULL)
		return;

	/* Only attach to CPUs that provide _CPC. */
	handle = acpi_get_handle(parent);
	if (handle == NULL ||
	    ACPI_FAILURE(AcpiEvaluateObject(handle, "_CPC", NULL, NULL)))
		return;

	if (BUS_ADD_CHILD(parent, 0, "acpi_cppc",
	    device_get_unit(parent)) == NULL)
		device_printf(parent, "add acpi_cppc child failed\n");
}

static int
acpi_cppc_probe(device_t dev)
{
	if (resource_disabled("acpi_cppc", 0))
		return (ENXIO);

	device_set_desc(dev, "ACPI CPPC CPU Frequency Control");
	return (BUS_PROBE_DEFAULT);
}

static int
acpi_cppc_attach(device_t dev)
{
	struct acpi_cppc_softc *sc;
	ACPI_GENERIC_ADDRESS gas;
	ACPI_BUFFER buf;
	ACPI_OBJECT *pkg;
	ACPI_STATUS status;
	bus_space_handle_t enable_bsh;
	uint32_t count, revision;
	int error;
	bool ok;

	sc = device_get_softc(dev);
	sc->dev = dev;
	sc->handle = acpi_get_handle(dev);
	sc->bst = bus_get_bus_tag(dev);
	if (sc->bst == NULL) {
		device_printf(dev, "no bus space tag\n");
		return (ENXIO);
	}

	buf.Pointer = NULL;
	buf.Length = ACPI_ALLOCATE_BUFFER;
	status = AcpiEvaluateObject(sc->handle, "_CPC", NULL, &buf);
	if (ACPI_FAILURE(status))
		return (ENXIO);
	pkg = (ACPI_OBJECT *)buf.Pointer;
	error = ENXIO;
	if (!ACPI_PKG_VALID(pkg, 6) ||
	    cppc_get_int(pkg, CPPC_NUM_ENTRIES, CPPC_COUNT_MIN, &count) != 0 ||
	    cppc_get_int(pkg, CPPC_REVISION, count, &revision) != 0) {
		device_printf(dev, "invalid _CPC package\n");
		goto out;
	}

	/*
	 * Set up the desired-performance register first: the
	 * performance levels may be registers of the same PCC channel.
	 */
	memset(&gas, 0, sizeof(gas));
	ok = cppc_get_gas(pkg, CPPC_DESIRED_REG, count, &gas) == 0;
	if (ok) {
		if (gas.SpaceId == ACPI_ADR_SPACE_PLATFORM_COMM)
			ok = cppc_pcc_attach(sc, &gas);
		else
			ok = cppc_map_gas(sc->bst, &gas,
			    &sc->desired_bsh) == 0;
	}
	if (!ok) {
		/*
		 * Don't complain too loudly, it may just be that the
		 * platform is using FFixedHW or an unsupported PCC
		 * subspace type.
		 */
		if (bootverbose)
			device_printf(dev, "no usable desired-performance "
			    "register (space %d)\n", gas.SpaceId);
		goto out;
	}
	sc->desired_width = gas.BitWidth;

	/* The performance levels may each be an integer or a register. */
	if (cppc_get_val(sc, pkg, CPPC_HIGHEST_PERF, count,
	    &sc->highest_perf) != 0 ||
	    cppc_get_val(sc, pkg, CPPC_NOMINAL_PERF, count,
	    &sc->nominal_perf) != 0 ||
	    cppc_get_val(sc, pkg, CPPC_LOWEST_PERF, count,
	    &sc->lowest_perf) != 0 ||
	    sc->nominal_perf == 0 || sc->lowest_perf > sc->highest_perf) {
		device_printf(dev, "unsupported _CPC performance levels\n");
		goto out;
	}

	/*
	 * Nominal frequency lets us convert between abstract performance
	 * units and real frequencies.
	 * If absent the performance units are exposed as-is.
	 */
	if (cppc_get_val(sc, pkg, CPPC_NOMINAL_FREQ, count,
	    &sc->nominal_mhz) != 0)
		sc->nominal_mhz = 0;

	/* If the platform has a CPPC enable register, enable CPPC. */
	if (cppc_get_gas(pkg, CPPC_ENABLE_REG, count, &gas) == 0) {
		if (gas.SpaceId == ACPI_ADR_SPACE_PLATFORM_COMM) {
			if (sc->pcc != NULL && sc->pcc ==
			    acpi_pcc_get_channel(gas.AccessWidth)) {
				acpi_pcc_lock(sc->pcc);
				if (acpi_pcc_write(sc->pcc, gas.Address,
				    gas.BitWidth, 1) == 0)
					(void)acpi_pcc_cmd(sc->pcc,
					    CPPC_PCC_CMD_WRITE);
				acpi_pcc_unlock(sc->pcc);
			}
		} else if (cppc_map_gas(sc->bst, &gas, &enable_bsh) == 0) {
			cppc_reg_write(sc->bst, enable_bsh, gas.BitWidth, 1);
			bus_space_unmap(sc->bst, enable_bsh,
			    gas.BitWidth / 8);
		}
	}

	if (bootverbose)
		device_printf(dev, "_CPC rev %u, perf %u-%u%s\n",
		    revision, sc->lowest_perf, sc->highest_perf,
		    sc->nominal_mhz != 0 ? " (frequency known)" : "");

	cpufreq_register(dev);
	error = 0;
out:
	if (buf.Pointer != NULL)
		AcpiOsFree(buf.Pointer);
	return (error);
}

static int
acpi_cppc_detach(device_t dev)
{
	struct acpi_cppc_softc *sc;

	sc = device_get_softc(dev);
	if (cpufreq_unregister(dev) != 0)
		return (EBUSY);
	if (sc->pcc == NULL && sc->desired_width != 0)
		bus_space_unmap(sc->bst, sc->desired_bsh,
		    sc->desired_width / 8);
	return (0);
}

/* Convert an abstract performance level to MHz and back. */
static uint32_t
cppc_perf_to_mhz(struct acpi_cppc_softc *sc, uint32_t perf)
{
	if (sc->nominal_mhz == 0)
		return (perf);
	return ((uint64_t)perf * sc->nominal_mhz / sc->nominal_perf);
}

static uint32_t
cppc_mhz_to_perf(struct acpi_cppc_softc *sc, uint32_t mhz)
{
	uint32_t perf;

	if (sc->nominal_mhz == 0)
		perf = mhz;
	else
		perf = ((uint64_t)mhz * sc->nominal_perf +
		    sc->nominal_mhz / 2) / sc->nominal_mhz;
	if (perf < sc->lowest_perf)
		perf = sc->lowest_perf;
	else if (perf > sc->highest_perf)
		perf = sc->highest_perf;
	return (perf);
}

static int
acpi_cppc_settings(device_t dev, struct cf_setting *sets, int *count)
{
	struct acpi_cppc_softc *sc;
	uint32_t mhz, prev, perf, range;
	int i, n, nlev;

	sc = device_get_softc(dev);
	if (sets == NULL || count == NULL)
		return (EINVAL);

	range = sc->highest_perf - sc->lowest_perf;
	nlev = range == 0 ? 1 : CPPC_MAX_LEVELS;
	if (*count < nlev)
		return (E2BIG);
	memset(sets, CPUFREQ_VAL_UNKNOWN, sizeof(*sets) * nlev);

	n = 0;
	prev = 0;
	for (i = 0; i < nlev; i++) {
		perf = sc->highest_perf - (nlev > 1 ?
		    (uint64_t)range * i / (nlev - 1) : 0);
		mhz = cppc_perf_to_mhz(sc, perf);
		if (n > 0 && CPUFREQ_CMP(mhz, prev))
			continue;
		prev = mhz;
		sets[n].freq = mhz;
		sets[n].dev = dev;
		n++;
	}
	*count = n;

	return (0);
}

static int
acpi_cppc_set(device_t dev, const struct cf_setting *set)
{
	struct acpi_cppc_softc *sc;
	uint32_t perf;
	int error;

	if (set == NULL)
		return (EINVAL);
	sc = device_get_softc(dev);

	perf = cppc_mhz_to_perf(sc, set->freq);
	if (sc->pcc != NULL) {
		acpi_pcc_lock(sc->pcc);
		error = acpi_pcc_write(sc->pcc, sc->pcc_desired_off,
		    sc->desired_width, perf);
		if (error == 0)
			error = acpi_pcc_cmd(sc->pcc, CPPC_PCC_CMD_WRITE);
		acpi_pcc_unlock(sc->pcc);
		if (error != 0)
			return (error);
		sc->pcc_last_perf = perf;
		return (0);
	}
	cppc_reg_write(sc->bst, sc->desired_bsh, sc->desired_width, perf);
	return (0);
}

static int
acpi_cppc_get(device_t dev, struct cf_setting *set)
{
	struct acpi_cppc_softc *sc;
	uint32_t perf;

	if (set == NULL)
		return (EINVAL);
	sc = device_get_softc(dev);

	memset(set, CPUFREQ_VAL_UNKNOWN, sizeof(*set));
	set->dev = dev;

	/*
	 * A zero means firmware was never asked for anything and is
	 * running its boot default, which we cannot know.  Reading
	 * back through a PCC channel would cost a command round-trip
	 * for every query, so report the last request instead there.
	 */
	if (sc->pcc != NULL)
		perf = sc->pcc_last_perf;
	else
		perf = cppc_reg_read(sc->bst, sc->desired_bsh,
		    sc->desired_width);
	set->freq = perf != 0 ? cppc_perf_to_mhz(sc, perf) :
	    CPUFREQ_VAL_UNKNOWN;

	return (0);
}

static int
acpi_cppc_type(device_t dev, int *type)
{
	if (type == NULL)
		return (EINVAL);

	*type = CPUFREQ_TYPE_ABSOLUTE | CPUFREQ_FLAG_UNCACHED;
	return (0);
}
