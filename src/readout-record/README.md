# Readout record (opt-in)

The readout record stream of the accelerator (Scala `supportReadoutPush`, the application's record
ports, and the QShell include) as patches over the mover base (2d92438). They are applied only by the
record image (`microblossom-circuit-level-d9-readout-record-v80-r5-app`); the plain image's sources are
unchanged, so its derivations are unchanged.

- scala.patch: src/fpga (generator option, bus record stream, host)
- coprocessor-application.patch: src/qshell/rtl/microblossom_coprocessor_application.sv
- vfpga-top.patch: src/qshell/app/src/microblossom-coprocessor/vfpga_top.svh
