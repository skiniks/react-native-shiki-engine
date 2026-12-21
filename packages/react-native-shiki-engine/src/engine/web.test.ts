import { describe, expect, it, vi } from 'vite-plus/test'

vi.mock('react-native', () => ({
  AppState: { addEventListener: vi.fn(() => ({ remove: vi.fn() })) },
  Platform: { OS: 'web' },
  TurboModuleRegistry: undefined,
}))

describe('on react-native-web', () => {
  it('reports the native engine as unavailable instead of throwing', async () => {
    const { isNativeEngineAvailable } = await import('./index')
    expect(isNativeEngineAvailable()).toBe(false)
  })

  it('fails to create the engine with a clear error', async () => {
    const { createNativeEngine } = await import('./index')
    expect(() => createNativeEngine()).toThrow('Native engine not available')
  })
})
