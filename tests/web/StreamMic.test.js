import { mount } from '@vue/test-utils'
import { describe, expect, it } from 'vitest'
import { ref } from 'vue'

import Network from '../../src_assets/common/assets/web/configs/tabs/Network.vue'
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

  it.each(['linux', 'freebsd', 'macos', 'windows'])('saves an explicit virtual sink on %s', async platform => {
    const { wrapper, config } = mountAudioVideo(platform)
    await wrapper.get('#virtual_sink').setValue('dedicated_mic')
    expect(config.virtual_sink).toBe('dedicated_mic')
    wrapper.unmount()
  })

  it.each([47989, 50000])('advertises the microphone port for base port %i', port => {
    const wrapper = mount(Network, {
      props: { config: { port, origin_web_ui_allowed: 'lan' } },
      global: { mocks: { $t: key => key } },
    })
    const udpRow = wrapper.findAll('tr').find(row => row.text().includes('config.port_udp'))
    expect(udpRow.findAll('td')[1].text()).toBe(`${port + 9} - ${port + 12}`)
    wrapper.unmount()
  })

  it('hides the option on Windows, which has no microphone redirect', () => {
    const { wrapper } = mountAudioVideo('windows')
    expect(wrapper.find('#stream_mic').exists()).toBe(false)
    wrapper.unmount()
  })
})
