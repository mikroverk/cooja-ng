/*
 * capabilities — `test_runner capabilities --json`: what this build can run,
 * observe and check, for an agent to read before it writes a scenario
 * (agent-sim protocol, docs/design/agent-plan.md).  Targets, media and
 * services come from the registries; nothing is advertised that the batch
 * runner does not implement.
 */
#ifndef SIM_CAPABILITIES_H
#define SIM_CAPABILITIES_H

#include <stdio.h>

/* Print the capabilities document as JSON.  Returns 0. */
int csim_print_capabilities(FILE *out);

#endif /* SIM_CAPABILITIES_H */
