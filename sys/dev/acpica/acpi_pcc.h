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
 * ACPI Platform Communications Channel (PCC), ACPI spec chapter 14.
 * The caller must include contrib/dev/acpica/include/acpi.h first.
 */

#ifndef _ACPI_PCC_H_
#define	_ACPI_PCC_H_

struct acpi_pcc_channel;

/*
 * Look up a PCC subspace by its ID (the index of its entry in the
 * PCCT).  Returns NULL if there is no PCCT, the ID is out of range or
 * the subspace is of an unsupported type.
 */
struct acpi_pcc_channel *acpi_pcc_get_channel(int id);

/*
 * The channel lock must be held around any command and the reads and
 * writes of the communication space belonging to it.
 */
void	acpi_pcc_lock(struct acpi_pcc_channel *chan);
void	acpi_pcc_unlock(struct acpi_pcc_channel *chan);

/* Read or write a register in the communication space. */
int	acpi_pcc_read(struct acpi_pcc_channel *chan, uint64_t offset,
	    int width, uint64_t *val);
int	acpi_pcc_write(struct acpi_pcc_channel *chan, uint64_t offset,
	    int width, uint64_t val);

/* Send a command, ring the doorbell and wait for its completion. */
int	acpi_pcc_cmd(struct acpi_pcc_channel *chan, uint16_t cmd);

#endif /* !_ACPI_PCC_H_ */
