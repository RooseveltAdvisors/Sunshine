import { afterEach, describe, expect, it } from 'vitest'
import { createRouter, createWebHistory } from 'vue-router'

/**
 * @brief Point the test document at a page URL with the base element the server would send.
 *
 * @param {string} baseHref The href of the base element.
 * @param {string} path Path of the page within the document origin.
 */
function loadPage(baseHref, path) {
  document.head.querySelectorAll('base').forEach(element => element.remove())
  const base = document.createElement('base')
  base.setAttribute('href', baseHref)
  document.head.prepend(base)
  globalThis.history.replaceState({}, '', path)
}

describe('web UI base path', () => {
  afterEach(() => {
    document.head.querySelectorAll('base').forEach(element => element.remove())
    globalThis.history.replaceState({}, '', '/')
  })

  it.each([
    ['/', '/pin', '/pin'],
    ['/', '/apps/', '/apps/'],
    ['/', '/logout/', '/logout/'],
    ['/', '/unknown/deep/link', '/unknown/deep/link'],
    ['/sunshine/', '/sunshine/', '/'],
    ['/sunshine/', '/sunshine/troubleshooting', '/troubleshooting'],
    ['/apps/', '/apps/', '/'],
    ['/apps/', '/apps/config', '/config'],
    ['/proxy/config/', '/proxy/config/', '/'],
    ['/proxy/config/', '/proxy/config/apps', '/apps'],
    ['/a/b/sunshine/', '/a/b/sunshine/pin', '/pin'],
  ])('with base %s, routes %s as %s and keeps router links under the base', (baseHref, path, route) => {
    loadPage(baseHref, path)
    const history = createWebHistory()
    const router = createRouter({ history, routes: [{ path: '/:pathMatch(.*)*', component: {} }] })

    expect(history.base).toBe(baseHref.replace(/\/$/, ''))
    expect(history.location.replace(/\/$/, '') || '/').toBe(route.replace(/\/$/, '') || '/')
    expect(router.resolve('/troubleshooting').href).toBe(`${baseHref}troubleshooting`)
    history.destroy()
  })
})
