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
 * Support for the ACPI Platform Communications Channel (PCC), ACPI
 * spec chapter 14: shared memory command channels between the OS and
 * the platform (power management) firmware, used among others by CPPC.
 *
 * Subspace types 0 (generic), 1 and 2 (HW-reduced) are supported, in
 * polled mode only: commands ring the doorbell and busy-wait for the
 * command complete flag, so the completion interrupt of types 1 and 2
 * is not needed.  The extended (3/4) and HW-registers-based (5) types
 * are not supported.
 */

#include <sys/cdefs.h>
#include "opt_acpi.h"
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/endian.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/time.h>

#include <contrib/dev/acpica/include/acpi.h>

#include <dev/acpica/acpi_pcc.h>

#define	PCC_SIGNATURE		0x50434300	/* "PCC" | subspace ID */

/* Status field of the shared memory region header. */
#define	PCC_STATUS_COMPLETE	0x0001
#define	PCC_STATUS_ERROR	0x0004

struct acpi_pcc_channel {
	struct mtx	 mtx;
	volatile ACPI_PCCT_SHARED_MEMORY *shmem;
	uint64_t	 length;
	ACPI_GENERIC_ADDRESS doorbell;
	uint64_t	 preserve;
	uint64_t	 write;
	uint32_t	 latency;	/* Nominal latency, us. */
	uint16_t	 turnaround;	/* Min request turnaround time, us. */
	sbintime_t	 last_cmd;
	bool		 cmd_sent;
	bool		 valid;
};

static MALLOC_DEFINE(M_PCC, "acpi_pcc", "ACPI PCC channels");

static struct acpi_pcc_channel *pcc_channels;
static int pcc_nchannels = -1;	/* Not initialized yet. */

static void
acpi_pcc_init_channel(struct acpi_pcc_channel *chan, int id,
    ACPI_SUBTABLE_HEADER *hdr)
{
	ACPI_PCCT_SUBSPACE *sub;
	uint32_t sig;

	/*
	 * The fields we use are laid out identically in the generic
	 * (type 0) and HW-reduced (types 1 and 2) subspace structures,
	 * except that the latter start with the platform interrupt
	 * data, which polled operation does not use.
	 */
	switch (hdr->Type) {
	case ACPI_PCCT_TYPE_GENERIC_SUBSPACE:
	case ACPI_PCCT_TYPE_HW_REDUCED_SUBSPACE:
	case ACPI_PCCT_TYPE_HW_REDUCED_SUBSPACE_TYPE2:
		break;
	default:
		return;
	}
	sub = (ACPI_PCCT_SUBSPACE *)hdr;
	if (sub->BaseAddress == 0 ||
	    sub->Length < sizeof(ACPI_PCCT_SHARED_MEMORY))
		return;

	chan->shmem = AcpiOsMapMemory(sub->BaseAddress, sub->Length);
	if (chan->shmem == NULL)
		return;
	chan->length = sub->Length;
	chan->doorbell = sub->DoorbellRegister;
	chan->preserve = sub->PreserveMask;
	chan->write = sub->WriteMask;
	chan->latency = sub->Latency;
	chan->turnaround = sub->MinTurnaroundTime;
	mtx_init(&chan->mtx, "pcc channel", NULL, MTX_DEF);
	chan->valid = true;

	sig = le32toh(chan->shmem->Signature);
	if (sig != (PCC_SIGNATURE | id))
		printf("acpi_pcc: unexpected signature %#x for subspace %d\n",
		    sig, id);
}

static void
acpi_pcc_init(void)
{
	ACPI_TABLE_PCCT *pcct;
	ACPI_SUBTABLE_HEADER *hdr;
	ACPI_STATUS status;
	char *ptr, *end;
	int count, i;

	status = AcpiGetTable(ACPI_SIG_PCCT, 1, (ACPI_TABLE_HEADER **)&pcct);
	if (ACPI_FAILURE(status)) {
		pcc_nchannels = 0;
		return;
	}

	ptr = (char *)pcct + sizeof(ACPI_TABLE_PCCT);
	end = (char *)pcct + pcct->Header.Length;
	count = 0;
	while (ptr + sizeof(ACPI_SUBTABLE_HEADER) <= end) {
		hdr = (ACPI_SUBTABLE_HEADER *)ptr;
		if (hdr->Length == 0 || ptr + hdr->Length > end)
			break;
		count++;
		ptr += hdr->Length;
	}
	if (count == 0) {
		pcc_nchannels = 0;
		return;
	}

	pcc_channels = malloc(count * sizeof(*pcc_channels), M_PCC,
	    M_WAITOK | M_ZERO);
	ptr = (char *)pcct + sizeof(ACPI_TABLE_PCCT);
	for (i = 0; i < count; i++) {
		hdr = (ACPI_SUBTABLE_HEADER *)ptr;
		acpi_pcc_init_channel(&pcc_channels[i], i, hdr);
		ptr += hdr->Length;
	}
	pcc_nchannels = count;
}

struct acpi_pcc_channel *
acpi_pcc_get_channel(int id)
{
	/*
	 * Callers are device attach routines, serialized by the bus
	 * topology lock, so a lazy initialization needs no locking of
	 * its own.
	 */
	bus_topo_assert();
	if (pcc_nchannels == -1)
		acpi_pcc_init();
	if (id < 0 || id >= pcc_nchannels || !pcc_channels[id].valid)
		return (NULL);
	return (&pcc_channels[id]);
}

void
acpi_pcc_lock(struct acpi_pcc_channel *chan)
{
	mtx_lock(&chan->mtx);
}

void
acpi_pcc_unlock(struct acpi_pcc_channel *chan)
{
	mtx_unlock(&chan->mtx);
}

/*
 * Register offsets are relative to the communication space, which
 * starts right after the shared memory region header.
 */
#define	PCC_COMM_SPACE_OFF	sizeof(ACPI_PCCT_SHARED_MEMORY)

int
acpi_pcc_read(struct acpi_pcc_channel *chan, uint64_t offset, int width,
    uint64_t *val)
{
	volatile char *addr;

	mtx_assert(&chan->mtx, MA_OWNED);
	offset += PCC_COMM_SPACE_OFF;
	if (offset + width / 8 > chan->length)
		return (EINVAL);
	addr = (volatile char *)chan->shmem + offset;
	switch (width) {
	case 8:
		*val = *(volatile uint8_t *)addr;
		break;
	case 16:
		*val = le16toh(*(volatile uint16_t *)addr);
		break;
	case 32:
		*val = le32toh(*(volatile uint32_t *)addr);
		break;
	case 64:
		*val = le64toh(*(volatile uint64_t *)addr);
		break;
	default:
		return (EINVAL);
	}
	return (0);
}

int
acpi_pcc_write(struct acpi_pcc_channel *chan, uint64_t offset, int width,
    uint64_t val)
{
	volatile char *addr;

	mtx_assert(&chan->mtx, MA_OWNED);
	offset += PCC_COMM_SPACE_OFF;
	if (offset + width / 8 > chan->length)
		return (EINVAL);
	addr = (volatile char *)chan->shmem + offset;
	switch (width) {
	case 8:
		*(volatile uint8_t *)addr = val;
		break;
	case 16:
		*(volatile uint16_t *)addr = htole16(val);
		break;
	case 32:
		*(volatile uint32_t *)addr = htole32(val);
		break;
	case 64:
		*(volatile uint64_t *)addr = htole64(val);
		break;
	default:
		return (EINVAL);
	}
	return (0);
}

/*
 * Wait for the platform to flag the last command complete.  The
 * nominal latency is a per-command worst case; allow a generous
 * multiple of it before declaring the channel wedged.
 */
static int
acpi_pcc_wait(struct acpi_pcc_channel *chan)
{
	uint16_t status;
	int timeout;

	/*
	 * Cap the budget so a rogue latency value in the PCCT cannot
	 * make us busy-wait for more than a second.
	 */
	timeout = imin(imax(chan->latency, 100), 100000) * 10;
	while (timeout > 0) {
		status = le16toh(chan->shmem->Status);
		if ((status & PCC_STATUS_ERROR) != 0)
			return (EIO);
		if ((status & PCC_STATUS_COMPLETE) != 0)
			return (0);
		DELAY(5);
		timeout -= 5;
	}
	return (ETIMEDOUT);
}

int
acpi_pcc_cmd(struct acpi_pcc_channel *chan, uint16_t cmd)
{
	ACPI_STATUS status;
	sbintime_t delta;
	uint64_t val;
	int error;

	mtx_assert(&chan->mtx, MA_OWNED);

	if (chan->cmd_sent) {
		/* The channel must be free before a new command. */
		error = acpi_pcc_wait(chan);
		if (error != 0 && error != EIO)
			return (error);

		/* Honor the minimum request turnaround time. */
		delta = sbinuptime() - chan->last_cmd;
		if (delta < chan->turnaround * SBT_1US)
			DELAY((chan->turnaround * SBT_1US - delta) / SBT_1US);
	}

	chan->shmem->Command = htole16(cmd);

	/*
	 * Clear the status word before ringing: the platform sets the
	 * command complete flag once it processed the command, but the
	 * flag starts out set, as it also means "channel free", so
	 * polling without clearing it first would succeed immediately
	 * and read back data the platform never produced.
	 */
	chan->shmem->Status = 0;

	/* Ring the doorbell. */
	val = 0;
	status = AcpiRead(&val, &chan->doorbell);
	if (ACPI_FAILURE(status))
		return (ENXIO);
	status = AcpiWrite((val & chan->preserve) | chan->write,
	    &chan->doorbell);
	if (ACPI_FAILURE(status))
		return (ENXIO);
	chan->cmd_sent = true;
	chan->last_cmd = sbinuptime();

	return (acpi_pcc_wait(chan));
}
