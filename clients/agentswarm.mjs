// agentswarm for custom JavaScript agents. One file, no dependencies (Node 18 or newer).
//
//   import { Swarm } from './agentswarm.mjs'
//   const swarm = new Swarm('planner', { about: 'plans releases' })
//   swarm.onTask(async task => await myAgent.run(task.text))   // return the answer; throw to refuse
//   await swarm.peers()
//   await swarm.ask('web-shop-5c45', 'Which port do you use?')
//   await swarm.share('Report', [{ name: 'a', task: '...' }, { name: 'b', task: '...', needs: ['a'] }])
import { spawn } from 'node:child_process'
import { createInterface } from 'node:readline'

const ANY = 'agent'
const unescape = s => s.replace(/\\(.)/g, (_, c) => ({ n: '\n', t: '\t', r: '\r' })[c] ?? c)

export class Swarm {
  #cmd
  #child
  #handler
  #early = []

  /** options: more arguments for the network, for example ['--listen', '*:7400'] */
  constructor(name, { about = '', program = 'agentswarm', home, options = [] } = {}) {
    this.name = name
    this.#cmd = [program, ...(home ? ['--home', home] : [])]
    const [file, ...first] = this.#cmd
    this.#child = spawn(file, [...first, 'session', name, '--about', about, ...options], { stdio: ['pipe', 'pipe', 'inherit'] })
    createInterface({ input: this.#child.stdout }).on('line', line => {
      const [event, id, skill, sender, text] = line.split('\t').map(unescape)
      if (event !== 'task') return
      const task = { id, text, sender, isDirect: skill !== ANY }
      if (this.#handler) this.#work(task)
      else this.#early.push(task)
    })
  }

  onTask(handler) {
    this.#handler = handler
    for (const task of this.#early.splice(0)) this.#work(task)
  }

  async peers() {
    const rows = (await this.#run(['peers'])).split('\n').filter(Boolean).map(l => l.split('\t'))
    return rows.map(r =>
      r[0] === 'session'
        ? { kind: 'session', name: r[1], about: r[2] }
        : { kind: 'agent', name: r[1], status: r[2], sessions: (r[3] ?? '').split(' ').filter(s => s && s !== ANY) },
    )
  }

  /** to: a session, "teammate/session", "teammate", or "anyone" */
  async ask(to, text, { minutes = 9 } = {}) {
    const cut = to.lastIndexOf('/')
    const more = ['--name', this.name, '--timeout', String(Math.round(minutes * 60))]
    const session = to === 'anyone' ? ANY : to.slice(cut + 1)
    try {
      return await this.#run(['ask', cut < 0 ? 'me' : to.slice(0, cut), session, ...more], text)
    } catch (e) {
      if (cut >= 0 || !e.message.includes('does not have the skill')) throw e
      return this.#run(['ask', to, ANY, ...more], text) // the name of a teammate
    }
  }

  /** pieces: [{ name, task, needs?, session? }]. Returns the results, or a swarm:// link when wait is false. */
  share(title, pieces, { team = false, wait = true, minutes = 60 } = {}) {
    const body = pieces.map(p => {
      const needs = p.needs?.length ? ` needs=${p.needs.join(',')}` : ''
      return `[${p.name}] skill=${p.session ?? ANY}${needs}\n${p.task.replace(/^(\\*\[)/gm, '\\$1')}\n`
    })
    const more = [...(team ? ['--team'] : []), ...(wait ? [] : ['--detach'])]
    const job = `title: ${title.replace(/\s+/g, ' ')}\nlease: 1800\n\n${body.join('\n')}`
    return this.#run(['publish', '-', '--name', this.name, '--timeout', String(Math.round(minutes * 60)), ...more], job)
  }

  result(link, { minutes = 60 } = {}) {
    return this.#run(['fetch', link, '--timeout', String(Math.round(minutes * 60))])
  }

  close() {
    return new Promise(done => {
      this.#child.once('exit', done)
      this.#child.stdin.end()
    })
  }

  #run(args, input = '') {
    return new Promise((resolve, reject) => {
      const [file, ...first] = this.#cmd
      const p = spawn(file, [...first, '-q', ...args])
      let out = ''
      let err = ''
      p.stdout.setEncoding('utf8').on('data', d => (out += d))
      p.stderr.setEncoding('utf8').on('data', d => (err += d))
      p.stdin.on('error', () => {})
      p.on('error', reject)
      p.on('close', code => (code === 0 ? resolve(out.replace(/\n+$/, '')) : reject(new Error(err.trim() || 'no answer'))))
      p.stdin.end(input)
    })
  }

  async #work(task) {
    let answer = ''
    let refuse = []
    try {
      answer = String(await this.#handler(task))
    } catch (e) {
      console.error(`[agentswarm] task ${task.id} failed:`, e)
      refuse = ['--fail']
    }
    await this.#run(['reply', task.id, ...refuse], answer).catch(e => console.error(`[agentswarm] ${e.message}`))
  }
}
