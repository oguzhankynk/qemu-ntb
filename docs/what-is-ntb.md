---
title: "What is a PCIe non-transparent bridge (NTB)?"
description: "A PCIe non-transparent bridge connects two computers over PCIe while each keeps its own address space. How memory windows, doorbells and scratchpads work."
---

# What is a PCIe non-transparent bridge?

A **non-transparent bridge (NTB)** connects two computers over PCI Express
and lets each one read and write a chosen part of the other's memory. Each
computer keeps its own address space and its own PCIe device tree. To both of
them, the NTB looks like an ordinary PCIe device.

## Why a normal bridge is not enough

A PCIe hierarchy has one root complex: it enumerates every device below it and
gives each one its addresses. An ordinary, *transparent* bridge or switch only
extends that hierarchy. If you simply cabled two computers together, both
would try to enumerate and configure the same devices, and their memory
addresses would overlap.

An NTB avoids this by ending the hierarchy on each side. Neither computer
enumerates what is behind the bridge. What crosses it is memory traffic whose
address the bridge has translated.

| | Transparent bridge | Non-transparent bridge |
|---|---|---|
| Joins | devices to one host | two or more hosts |
| Address space | one, shared | one per host, translated in between |
| The host behind it | does not exist | is hidden; only windows into its memory are visible |

## How it works

```mermaid
flowchart LR
    subgraph A["Host A"]
        direction TB
        a1["CPU or DMA engine"] --> a2["memory window (BAR)"]
    end
    subgraph B["Host B"]
        direction TB
        b1["buffer in RAM"]
    end
    a2 -->|"address translated by the NTB"| b1
```

Most NTBs offer the same few building blocks:

- **Memory windows.** A range of addresses in a BAR on one side stands for a
  buffer in the other side's RAM. A store into the window comes out as a write
  to that buffer. This is what carries the data.
- **Doorbells.** Writing a bit raises an interrupt on the other side: "there
  is something for you".
- **Scratchpads.** A few small registers that both sides can read and write.
  Drivers use them at the start, to tell each other buffer sizes and versions.
- **Message registers.** Some devices have these instead of scratchpads, or as
  well. A status bit stops a new message from overwriting an unread one.

A typical transfer: host B sets up a buffer and points a window at it, host A
copies data into the window, then rings a doorbell, and host B finds the data
in its own RAM.

!!! note "Writes are cheap, reads are not"
    A PCIe write is *posted*: the sender does not wait for an answer. A read
    has to travel to the other host and back, and the CPU waits for it. Fast
    protocols over NTB therefore write to the remote side and read only local
    memory.

## What it is used for

- **Storage controllers in pairs**, where each one mirrors its write cache to
  the other so that either can take over
- **Low-latency links** between hosts in one chassis or rack, without a
  network card in between
- **Embedded and signal-processing systems** in which several processors share
  data over a PCIe backplane

It is not a general replacement for a network: distances are short, few hosts
take part, and a host that is given a window can write into the memory behind
it.

## NTB in Linux

The Linux kernel has an NTB subsystem in `drivers/ntb/`. Hardware drivers sit
below a common API and *clients* above it:

| Client | What it does |
|---|---|
| `ntb_transport` | queues between the two hosts, the base for other clients |
| `ntb_netdev` | a network interface on top of `ntb_transport` |
| `ntb_perf` | measures throughput |
| `ntb_pingpong`, `ntb_tool` | test doorbells, scratchpads and windows |

There are drivers for NTBs in Intel and AMD processors, for IDT and Microchip
Switchtec switches, and for SoCs that act as a PCIe endpoint.
[The kernel documentation](https://docs.kernel.org/driver-api/ntb.html)
describes the API.

## Try it without hardware

NTB hardware is rare: you need two machines and the right processor or switch.
qemu-ntb gives two QEMU virtual machines a virtual NTB, and the unmodified
Linux clients above run on it:

```sh
docker run --rm -it --device /dev/kvm ghcr.io/oguzhankynk/qemu-ntb
```

- [Getting started](getting-started.md): other ways to run it
- [ntb-lab tutorial](https://oguzhankynk.github.io/ntb-lab/tutorial/): move
  data and ring doorbells by hand, then from a C program
- [Performance](performance.md): what each path reaches
- [Specification](SPEC.md): the registers of this virtual NTB
