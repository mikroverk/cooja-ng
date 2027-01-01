/**
 * @file sim_limits.h
 * @brief The one node limit every per-node table is sized by.
 *
 * The config parser, event queue, radio medium, radio bus and JS test engine
 * used to carry their own limit of 128 each; a config with more nodes than
 * one of them was cut off or rejected.  They all derive from SIM_MAX_NODES
 * now, so raising it is one edit.  The radio medium keeps three per-pair
 * tables on the heap (rx_decisions, the neighbour and interference lists), so
 * their size grows with the square of this value; untouched pages cost no
 * resident memory.
 */
#ifndef SIM_LIMITS_H
#define SIM_LIMITS_H

#define SIM_MAX_NODES 1024

#endif /* SIM_LIMITS_H */
