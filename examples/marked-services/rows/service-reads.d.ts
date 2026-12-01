import type { Services } from './services.js'

/** The service names exported by this host. Both methods are already on ctx. */
export interface ServiceReads {
  use<K extends keyof Services>(name: K): Services[K]
  get<K extends keyof Services>(name: K): Services[K] | undefined
}
