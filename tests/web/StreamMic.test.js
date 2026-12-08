import { mount } from '@vue/test-utils'
import { describe, expect, it } from 'vitest'
import { ref } from 'vue'

import AudioVideo from '../../src_assets/common/assets/web/configs/tabs/AudioVideo.vue'
import configTabs from '../../src_assets/common/assets/web/configs/config_tabs.json'

function mountAudioVideo(platform) {
  const config = structuredClone(configTabs.find(tab => tab.id === 'av').options)
  const wrapper = mount(AudioVideo, {
    props: { platform, config },
    global: {
      mocks: { $t: key => key },
      provide: {
        platform: ref(platform),
        i18n: { t: key => key },
      },
      stubs: {
        AdapterNameSelector: true,
        DisplayOutputSelector: true,
        DisplayDeviceOptions: true,
        DisplayModesSettings: true,
      },
    },
  })
  return { wrapper, config }
}

describe('client microphone configuration', () => {
  it.each(['linux', 'freebsd', 'macos'])('offers the option enabled by default on %s and saves changes', async platform => {
    const { wrapper, config } = mountAudioVideo(platform)
    expect(config.stream_mic).toBe('enabled')
    expect(wrapper.get('#stream_mic').element.checked).toBe(true)
    await wrapper.get('#stream_mic').setValue(false)
    expect(config.stream_mic).toBe('disabled')
    wrapper.unmount()
  })

  it('hides the option on Windows, which has no microphone redirect', () => {
    const { wrapper } = mountAudioVideo('windows')
    expect(wrapper.find('#stream_mic').exists()).toBe(false)
    wrapper.unmount()
  })
})
