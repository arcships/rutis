exports.show = quantity => {
  const quote = rutis.call('quote', 'calculate', '3.2.1', quantity)
  return {
    formatted: rutis.call('words', 'intcomma', quote.amount),
    node_pid: process.pid,
    python_pid: quote.python_pid
  }
}
