import os
import rutis

def calculate(version, quantity):
    multiplier = rutis.call('versions', 'major', version)
    return {'amount': multiplier * quantity, 'python_pid': os.getpid()}
